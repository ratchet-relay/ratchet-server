/* SPDX-License-Identifier: AGPL-3.0-only */

#include <inttypes.h>
#include <stdatomic.h>
#include <string.h>

#include "ratchet/core/mem.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/platform/thread.h"
#include "rr_bench.h"

/* A held connection wakes this often to see whether the run was stopped. */
#define HOLD_STEP_US 100000u

typedef struct worker {
	bench_connect_run_t *run;
	rr_thread_t thread;
} worker_t;

struct bench_connect_run {
	bench_connect_t c;
	rrc_options_t *opts; /* built from c.conn, read by every thread */
	bench_sample_t before;
	uint64_t start_us;
	uint64_t end_us;          /* of a run with a duration, else UINT64_MAX */
	_Atomic uint64_t next;    /* the number of the next connect, from 0 */
	_Atomic uint32_t running; /* threads that did not end */
	_Atomic bool stop;        /* set when the run must end early */
	_Atomic bool failed;      /* a clock or a lock failed */
	uint32_t started;
	rr_mutex_t lock; /* guards report, iv and first_error */
	rrc_status_t first_error;
	bench_report_t report;
	bench_interval_t iv;
	worker_t workers[];
};

void bench_connect_defaults(bench_connect_t *c)
{
	memset(c, 0, sizeof(*c));
	c->conn.host = "127.0.0.1";
	c->conn.port = 7443u;
	c->connections = 1u;
	c->count = 1000u;
}

rr_status_t bench_connect_check(const bench_connect_t *c)
{
	const char *why = NULL;

	if (c->connections == 0 || c->connections > BENCH_CONNECTIONS_MAX) {
		fprintf(stderr, "rr_bench: --connections is 1 to %u (--connections = %u)\n",
		        BENCH_CONNECTIONS_MAX, (unsigned) c->connections);
		return RR_ERR_INVALID;
	}

	if (c->rate > BENCH_RATE_MAX) {
		fprintf(stderr, "rr_bench: --rate is at most %u (--rate = %" PRIu64 ")\n", BENCH_RATE_MAX,
		        c->rate);
		return RR_ERR_INVALID;
	}

	if (c->conn.cert_file == NULL || c->conn.key_file == NULL || c->conn.ca_file == NULL) {
		why = "--cert, --key and --ca are required";
	} else if (c->count > 0 && c->duration_us > 0) {
		why = "--count and --duration do not go together";
	} else if (c->count == 0 && c->duration_us == 0) {
		why = "--count or --duration is required";
	} else if (c->hold && c->duration_us == 0) {
		why = "--hold needs --duration";
	}

	if (why != NULL) {
		fprintf(stderr, "rr_bench: %s\n", why);
		return RR_ERR_INVALID;
	}

	return RR_OK;
}

/* k / rate seconds after the start, without an overflow for any k. */
static uint64_t planned_us(const bench_connect_run_t *run, uint64_t k)
{
	uint64_t rate = run->c.rate;

	return run->start_us + k / rate * 1000000u + k % rate * 1000000u / rate;
}

static bool now_us(bench_connect_run_t *run, uint64_t *out)
{
	if (rr_clock_monotonic_us(out) != RR_OK) {
		atomic_store(&run->failed, true);
		return false;
	}

	return true;
}

static bool lock(bench_connect_run_t *run)
{
	if (rr_mutex_lock(&run->lock) != RR_OK) {
		atomic_store(&run->failed, true);
		return false;
	}

	return true;
}

static void unlock(bench_connect_run_t *run)
{
	if (rr_mutex_unlock(&run->lock) != RR_OK) {
		atomic_store(&run->failed, true);
	}
}

static void record(bench_connect_run_t *run, rrc_status_t st, uint64_t us)
{
	if (!lock(run)) {
		return;
	}

	bench_conn_report_t *p = &run->report.conn;

	p->attempts++;

	if (st == RRC_OK) {
		bench_report_latency(&run->report, &run->iv, us);
		p->held += run->c.hold ? 1u : 0u;
	} else {
		p->errors++;
		bench_interval_error(&run->iv);
		run->first_error = run->first_error == RRC_OK ? st : run->first_error;
	}

	unlock(run);
}

/* Sleep until the end of the run, or until it is stopped. */
static void hold_until_end(bench_connect_run_t *run)
{
	uint64_t now = 0;

	while (!atomic_load(&run->stop) && now_us(run, &now) && now < run->end_us) {
		uint64_t left = run->end_us - now;

		rr_clock_sleep_us(left < HOLD_STEP_US ? left : HOLD_STEP_US);
	}
}

static void *work(void *arg)
{
	worker_t *w = arg;
	bench_connect_run_t *run = w->run;
	const bench_connect_t *c = &run->c;
	uint64_t now = 0;

	while (!atomic_load(&run->stop) && now_us(run, &now)) {
		uint64_t k = atomic_fetch_add(&run->next, 1u);
		uint64_t planned = c->rate > 0 ? planned_us(run, k) : now;

		if ((c->count > 0 && k >= c->count) || planned >= run->end_us) {
			break;
		}

		if (planned > now) {
			rr_clock_sleep_us(planned - now);
		}

		rrc_conn_t *conn = NULL;
		rrc_status_t st = rrc_connect(run->opts, &conn);

		if (!now_us(run, &now)) {
			rrc_close(conn);
			break;
		}

		record(run, st, now > planned ? now - planned : 0);

		if (c->hold) {
			hold_until_end(run);
			rrc_close(conn);
			break;
		}

		rrc_close(conn);
	}

	atomic_fetch_sub(&run->running, 1u);
	return NULL;
}

static void join_started(bench_connect_run_t *run)
{
	for (uint32_t i = 0; i < run->started; i++) {
		if (rr_thread_join(&run->workers[i].thread, NULL) != RR_OK) {
			atomic_store(&run->failed, true);
		}
	}
}

rr_status_t bench_connect_start(const bench_connect_t *c, bench_connect_run_t **out)
{
	size_t size = sizeof(bench_connect_run_t) + (size_t) c->connections * sizeof(worker_t);
	bench_connect_run_t *run = rr_zalloc(RR_MEM_MISC, 1, size);

	*out = NULL;

	if (run == NULL) {
		return RR_ERR_NOMEM;
	}

	run->c = *c;

	rr_status_t st = bench_node_options(&c->conn, &run->opts);

	if (st == RR_OK) {
		st = rr_mutex_init(&run->lock);
	}

	if (st != RR_OK) {
		rrc_options_free(run->opts);
		rr_free(run);
		return st;
	}

	st = bench_sample_take(&run->before);

	if (st == RR_OK) {
		run->start_us = run->before.mono_us;
		run->end_us = c->duration_us > 0 ? run->start_us + c->duration_us : UINT64_MAX;
		bench_interval_start(&run->iv, c->interval_out, c->interval_us, run->start_us);
		atomic_store(&run->running, c->connections);
	}

	for (uint32_t i = 0; st == RR_OK && i < c->connections; i++) {
		run->workers[i].run = run;
		st = rr_thread_create(&run->workers[i].thread, work, &run->workers[i]);
		run->started += st == RR_OK ? 1u : 0u;
	}

	if (st != RR_OK) {
		atomic_store(&run->stop, true);
		join_started(run);
		rr_mutex_destroy(&run->lock);
		rrc_options_free(run->opts);
		rr_free(run);
		return st;
	}

	*out = run;
	return RR_OK;
}

bool bench_connect_poll(bench_connect_run_t *run)
{
	uint64_t now = 0;

	if (run->iv.out != NULL && now_us(run, &now) && lock(run)) {
		bench_interval_tick(&run->iv, now);
		unlock(run);
	}

	return atomic_load(&run->running) == 0;
}

rr_status_t bench_connect_finish(bench_connect_run_t *run, bench_report_t *r)
{
	bench_sample_t after;

	join_started(run);

	rr_status_t st = bench_sample_take(&after);

	if (st == RR_OK) {
		bench_interval_end(&run->iv, after.mono_us);
		memset(r, 0, sizeof(*r));
		r->conn = run->report.conn;
		r->conn.connections = run->c.connections;
		r->latency = run->report.latency;
		r->messages = r->conn.attempts - r->conn.errors;
		r->transactions = r->messages;
		bench_report_add(r, &run->before, &after);
	}

	if (st == RR_OK && atomic_load(&run->failed)) {
		st = RR_ERR_IO;
	}

	if (run->first_error != RRC_OK) {
		fprintf(stderr,
		        "rr_bench: %" PRIu64 " of %" PRIu64 " connects failed, the first with: %s\n",
		        run->report.conn.errors, run->report.conn.attempts, rrc_strerror(run->first_error));
	}

	rr_mutex_destroy(&run->lock);
	rrc_options_free(run->opts);
	rr_free(run);
	return st;
}
