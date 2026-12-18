/* SPDX-License-Identifier: AGPL-3.0-only */

#include <inttypes.h>
#include <stdatomic.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/platform/thread.h"
#include "rr_bench.h"

_Static_assert(BENCH_CONNECTIONS_MAX <= 1024u, "the index of a name takes at most 4 digits");
_Static_assert(BENCH_CONS_PREFIX_MAX + 5u == RRC_SUB_NAME_MAX, "prefix, '-' and the index");

/* A thread that waits wakes this often to see whether the run was stopped. */
#define STEP_MS 100u
#define IDLE_DEFAULT_US (10u * 1000000u)
#define TIMEOUT_DEFAULT_MS 10000u
#define OPEN_WAIT_FIRST_MS 50u

typedef struct worker {
	bench_consume_run_t *run;
	rr_thread_t thread;
	uint32_t index;
	rrc_consumer_t *cons;
	char name[RRC_SUB_NAME_MAX + 1u];
	bench_cons_check_t check;
	uint64_t messages;
	uint64_t batches;
	uint64_t acks;
	uint64_t value_bytes;
	uint64_t backlog;
	uint64_t unacked;
	rrc_status_t first_error;
	int first_server_error;
	bench_hist_t hist;
	bench_hist_t e2e;
	bool lock_ready;
	rr_mutex_t lock; /* guards iv_hist and iv_errors, which the poller takes at an interval end */
	bench_hist_t iv_hist;
	uint64_t iv_errors;
} worker_t;

struct bench_consume_run {
	bench_consume_t c;
	rrc_options_t *opts;           /* built from c.conn, read by every thread */
	rrc_consumer_options_t *copts; /* built from c, read by every thread */
	bench_sample_t before;
	uint64_t t0_us;
	uint64_t wall0_us;
	uint64_t end_us;          /* of a run with a duration, else UINT64_MAX */
	_Atomic uint32_t ready;   /* threads whose consumer opened */
	_Atomic uint32_t refused; /* threads whose consumer did not */
	_Atomic uint32_t running; /* threads that did not end */
	_Atomic bool go;
	_Atomic bool stop;
	_Atomic bool failed; /* a clock or a lock failed */
	bool begun;          /* go was set: before is taken */
	uint32_t started;
	bench_interval_t iv;
	worker_t workers[];
};

void bench_consume_defaults(bench_consume_t *c)
{
	memset(c, 0, sizeof(*c));
	c->conn.host = "127.0.0.1";
	c->conn.port = 7443u;
	c->connections = 1u;
	c->count = 10000u;
	c->ack_every = 1u;
	c->idle_us = IDLE_DEFAULT_US;
}

rr_status_t bench_consume_check(const bench_consume_t *c)
{
	const char *why = NULL;

	if (c->connections == 0 || c->connections > BENCH_CONNECTIONS_MAX) {
		fprintf(stderr, "rr_bench: --connections is 1 to %u (--connections = %u)\n",
		        BENCH_CONNECTIONS_MAX, (unsigned) c->connections);
		return RR_ERR_INVALID;
	}

	if (c->ack_every == 0 || c->ack_every > BENCH_CONS_ACK_EVERY_MAX) {
		fprintf(stderr, "rr_bench: --ack-every is 1 to %u (--ack-every = %u)\n",
		        BENCH_CONS_ACK_EVERY_MAX, (unsigned) c->ack_every);
		return RR_ERR_INVALID;
	}

	if (c->batch_max > RRC_BATCH_MESSAGES_MAX) {
		fprintf(stderr, "rr_bench: --batch-max is 0 to %u (--batch-max = %u)\n",
		        RRC_BATCH_MESSAGES_MAX, (unsigned) c->batch_max);
		return RR_ERR_INVALID;
	}

	if (c->batch_bytes != 0 && (c->batch_bytes < (4u << 10) || c->batch_bytes > (8u << 20))) {
		fprintf(stderr, "rr_bench: --batch-bytes is 0 or 4KB to 8MB (--batch-bytes = %u)\n",
		        (unsigned) c->batch_bytes);
		return RR_ERR_INVALID;
	}

	if (c->idle_us < BENCH_CONS_IDLE_MIN_MS * 1000u ||
	    c->idle_us > (uint64_t) BENCH_CONS_IDLE_MAX_MS * 1000u) {
		fprintf(stderr, "rr_bench: --idle is 100ms to 1h (--idle = %" PRIu64 " ms)\n",
		        c->idle_us / 1000u);
		return RR_ERR_INVALID;
	}

	if (c->prefix != NULL && (c->prefix[0] == '\0' || strlen(c->prefix) > BENCH_CONS_PREFIX_MAX)) {
		fprintf(stderr, "rr_bench: --subscription is 1 to %u bytes (--subscription = %s)\n",
		        BENCH_CONS_PREFIX_MAX, c->prefix);
		return RR_ERR_INVALID;
	}

	if (c->topic == NULL) {
		why = "--topic is required";
	} else if (!rr_topic_name_valid(c->topic)) {
		why = "--topic is not a valid topic name";
	} else if (c->conn.cert_file == NULL || c->conn.key_file == NULL || c->conn.ca_file == NULL) {
		why = "--cert, --key and --ca are required";
	} else if (c->count > 0 && c->duration_us > 0) {
		why = "--count and --duration do not go together";
	} else if (c->count == 0 && c->duration_us == 0) {
		why = "--count or --duration is required";
	}

	if (why != NULL) {
		fprintf(stderr, "rr_bench: %s\n", why);
		return RR_ERR_INVALID;
	}

	return RR_OK;
}

static bool now_us(bench_consume_run_t *run, uint64_t *out)
{
	if (rr_clock_monotonic_us(out) != RR_OK) {
		atomic_store(&run->failed, true);
		return false;
	}

	return true;
}

static void fail(worker_t *w, rrc_status_t st)
{
	if (w->first_error == RRC_OK) {
		w->first_error = st;
		w->first_server_error = w->cons != NULL ? rrc_consumer_server_error(w->cons) : 0;
	}
}

/* Count errors and a latency in the interval that runs; a lock that fails fails the run. */
static void interval_add(worker_t *w, uint64_t errors, const uint64_t *latency_us)
{
	if (w->run->iv.out == NULL) {
		return;
	}

	if (rr_mutex_lock(&w->lock) != RR_OK) {
		atomic_store(&w->run->failed, true);
		return;
	}

	w->iv_errors += errors;

	if (latency_us != NULL) {
		bench_hist_record(&w->iv_hist, *latency_us);
	}

	if (rr_mutex_unlock(&w->lock) != RR_OK) {
		atomic_store(&w->run->failed, true);
	}
}

/* Check and time each message of a batch that came at recv_wall_us. */
static void take_batch(worker_t *w, const rrc_batch_t *b, uint64_t recv_wall_us)
{
	const bench_consume_run_t *run = w->run;
	size_t count = b->count;

	w->batches++;
	w->messages += count;
	w->unacked += count;

	for (size_t i = 0; i < count; i++) {
		const rrc_message_t *m = rrc_batch_message(b, i);
		uint64_t planned = 0;
		bool header = bench_cons_check_message(&w->check, m, &planned);

		w->value_bytes += m->value_len;

		if (m->commit_time_us < run->wall0_us) {
			w->backlog++;
			continue;
		}

		uint64_t us = recv_wall_us > m->commit_time_us ? recv_wall_us - m->commit_time_us : 0;

		bench_hist_record(&w->hist, us);
		interval_add(w, 0, &us);

		if (header) {
			bench_hist_record(&w->e2e, recv_wall_us > planned ? recv_wall_us - planned : 0);
		}
	}
}

/* Whether the run of this consumer is over: its count came, or the duration passed. */
static bool done(const worker_t *w, uint64_t now)
{
	const bench_consume_t *c = &w->run->c;

	return c->count > 0 ? w->messages >= c->count : now >= w->run->end_us;
}

static uint32_t wait_ms(const worker_t *w, uint64_t now)
{
	uint64_t end = w->run->end_us;
	uint64_t ms = end == UINT64_MAX ? STEP_MS : (end > now ? (end - now) / 1000u : 0);

	return ms < STEP_MS ? (uint32_t) ms : STEP_MS;
}

static void ended(worker_t *w, rrc_status_t rc)
{
	fail(w, rc);

	if (rc == RRC_ERR_ENDED) {
		w->check.counts.ended++;
	} else {
		w->check.counts.lost++;
	}

	interval_add(w, 1u, NULL);
}

static void work_loop(worker_t *w)
{
	bench_consume_run_t *run = w->run;
	const bench_consume_t *c = &run->c;
	uint64_t now = 0;
	uint64_t progress = run->t0_us;
	uint64_t last = 0;

	while (!atomic_load(&run->stop) && now_us(run, &now) && !done(w, now)) {
		const rrc_batch_t *b = NULL;
		rrc_status_t rc = rrc_consumer_next(w->cons, wait_ms(w, now), &b);

		if (rc != RRC_OK) {
			ended(w, rc);
			return;
		}

		if (b->count == 0) {
			if (c->count > 0 && now_us(run, &now) && now - progress >= c->idle_us) {
				w->check.counts.stalls++;
				fail(w, RRC_ERR_TIMEOUT);
				interval_add(w, 1u, NULL);
				return;
			}

			continue;
		}

		uint64_t wall = 0;

		if (rr_clock_realtime_us(&wall) != RR_OK || !now_us(run, &progress)) {
			atomic_store(&run->failed, true);
			return;
		}

		take_batch(w, b, wall);
		last = b->last_sequence;

		if (w->unacked >= c->ack_every) {
			rc = rrc_consumer_ack(w->cons, last);

			if (rc != RRC_OK) {
				ended(w, rc);
				return;
			}

			w->acks++;
			w->unacked = 0;
		}
	}

	/* What came is acknowledged, so the name resumes after it. */
	if (w->unacked > 0 && !atomic_load(&run->stop)) {
		rrc_status_t rc = rrc_consumer_ack(w->cons, last);

		if (rc != RRC_OK) {
			ended(w, rc);
			return;
		}

		w->acks++;
		w->unacked = 0;
	}

	if (atomic_load(&run->stop)) {
		ended(w, RRC_ERR_IO);
	}
}

/* Open the consumer, again after an answer that was not taken, within the connection timeout. */
static rrc_status_t open_consumer(worker_t *w, const rrc_consumer_options_t *copts,
                                  int *server_error)
{
	bench_consume_run_t *run = w->run;
	const bench_consume_t *c = &run->c;
	uint64_t limit_us =
	    (uint64_t) (c->conn.timeout_ms > 0 ? c->conn.timeout_ms : TIMEOUT_DEFAULT_MS) * 1000u;
	uint32_t wait = OPEN_WAIT_FIRST_MS;
	uint64_t start = 0;
	uint64_t now = 0;
	rrc_status_t rc =
	    rrc_consumer_open(run->opts, c->topic, w->name, copts, &w->cons, server_error);

	if (!now_us(run, &start)) {
		return rc;
	}

	while (rrc_not_taken(rc, *server_error) && !atomic_load(&run->stop) && now_us(run, &now) &&
	       now - start + (uint64_t) wait * 1000u < limit_us) {
		rr_clock_sleep_ms(wait);
		wait = wait < STEP_MS ? wait * 2u : STEP_MS;
		rc = rrc_consumer_open(run->opts, c->topic, w->name, copts, &w->cons, server_error);
	}

	return rc;
}

static void *work(void *arg)
{
	worker_t *w = arg;
	bench_consume_run_t *run = w->run;
	int server_error = 0;
	rrc_status_t rc = open_consumer(w, run->copts, &server_error);

	if (rc != RRC_OK) {
		w->first_error = rc;
		w->first_server_error = server_error;
		atomic_fetch_add(&run->refused, 1u);
	} else {
		atomic_fetch_add(&run->ready, 1u);

		while (!atomic_load(&run->go)) {
			rr_clock_sleep_us(100u);
		}

		if (!atomic_load(&run->stop)) {
			work_loop(w);
		}
	}

	rrc_consumer_close(w->cons);
	w->cons = NULL;
	atomic_fetch_sub(&run->running, 1u);
	return NULL;
}

/* The batch limits of the run; the arguments were checked. */
static rr_status_t consumer_options(const bench_consume_t *c, rrc_consumer_options_t **out)
{
	rrc_status_t rc = rrc_consumer_options_new(out);

	if (rc == RRC_OK) {
		rc = rrc_consumer_options_set_batch_max_messages(*out, c->batch_max);
	}

	if (rc == RRC_OK) {
		rc = rrc_consumer_options_set_batch_max_bytes(*out, c->batch_bytes);
	}

	return rc == RRC_OK ? RR_OK : rc == RRC_ERR_NOMEM ? RR_ERR_NOMEM : RR_ERR_INVALID;
}

static rr_status_t worker_init(bench_consume_run_t *run, worker_t *w, uint32_t index)
{
	const bench_consume_t *c = &run->c;
	int n = c->prefix != NULL
	            ? snprintf(w->name, sizeof(w->name), "%s-%u", c->prefix, (unsigned) index)
	            : snprintf(w->name, sizeof(w->name), "rr_bench-%016" PRIx64 "-%u", c->run_id,
	                       (unsigned) index);

	w->run = run;
	w->index = index;

	if (n < 0 || (size_t) n >= sizeof(w->name)) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = bench_cons_check_init(&w->check);

	if (st != RR_OK) {
		return st;
	}

	st = rr_mutex_init(&w->lock);
	w->lock_ready = st == RR_OK;
	return st;
}

static void stop_all(bench_consume_run_t *run)
{
	atomic_store(&run->stop, true);
	atomic_store(&run->go, true);

	for (uint32_t i = 0; i < run->started; i++) {
		if (rr_thread_join(&run->workers[i].thread, NULL) != RR_OK) {
			atomic_store(&run->failed, true);
		}
	}

	run->started = 0;
}

static void free_run(bench_consume_run_t *run)
{
	for (uint32_t i = 0; i < run->c.connections; i++) {
		bench_cons_check_free(&run->workers[i].check);

		if (run->workers[i].lock_ready) {
			rr_mutex_destroy(&run->workers[i].lock);
		}
	}

	rrc_options_free(run->opts);
	rrc_consumer_options_free(run->copts);
	rr_free(run);
}

rr_status_t bench_consume_start(const bench_consume_t *c, bench_consume_run_t **out)
{
	size_t size = sizeof(bench_consume_run_t) + (size_t) c->connections * sizeof(worker_t);
	bench_consume_run_t *run = rr_zalloc(RR_MEM_MISC, 1, size);
	rr_status_t st = RR_OK;

	*out = NULL;

	if (run == NULL) {
		return RR_ERR_NOMEM;
	}

	run->c = *c;
	run->end_us = UINT64_MAX;
	st = bench_node_options(&c->conn, &run->opts);

	if (st == RR_OK) {
		st = consumer_options(c, &run->copts);
	}

	while (st == RR_OK && run->c.run_id == 0) {
		uint8_t raw[8];

		st = rr_crypto_random(raw, sizeof(raw));
		run->c.run_id = rr_get_le64(raw);
	}

	for (uint32_t i = 0; st == RR_OK && i < c->connections; i++) {
		st = worker_init(run, &run->workers[i], i);
	}

	if (st == RR_OK) {
		atomic_store(&run->running, c->connections);
	}

	for (uint32_t i = 0; st == RR_OK && i < c->connections; i++) {
		st = rr_thread_create(&run->workers[i].thread, work, &run->workers[i]);
		run->started += st == RR_OK ? 1u : 0u;
	}

	if (st != RR_OK) {
		stop_all(run);
		free_run(run);
		return st;
	}

	*out = run;
	return RR_OK;
}

/* Every consumer is open: the run starts now. */
static void begin(bench_consume_run_t *run)
{
	uint64_t wall = 0;

	run->begun = true;

	if (bench_sample_take(&run->before) != RR_OK || rr_clock_realtime_us(&wall) != RR_OK) {
		atomic_store(&run->failed, true);
		atomic_store(&run->stop, true);
	}

	run->t0_us = run->before.mono_us;
	run->wall0_us = wall;
	run->end_us = run->c.duration_us > 0 ? run->t0_us + run->c.duration_us : UINT64_MAX;
	bench_interval_start(&run->iv, run->c.interval_out, run->c.interval_us, run->t0_us);
	atomic_store(&run->go, true);
}

/* Move the interval latencies of every thread into the run's interval. */
static void gather(bench_consume_run_t *run)
{
	for (uint32_t i = 0; i < run->c.connections; i++) {
		worker_t *w = &run->workers[i];

		if (rr_mutex_lock(&w->lock) != RR_OK) {
			atomic_store(&run->failed, true);
			continue;
		}

		if (bench_hist_add(&run->iv.hist, &w->iv_hist) != RR_OK) {
			atomic_store(&run->failed, true);
		}

		run->iv.errors += w->iv_errors;
		memset(&w->iv_hist, 0, sizeof(w->iv_hist));
		w->iv_errors = 0;

		if (rr_mutex_unlock(&w->lock) != RR_OK) {
			atomic_store(&run->failed, true);
		}
	}
}

bool bench_consume_poll(bench_consume_run_t *run)
{
	uint64_t now = 0;

	if (!run->begun) {
		uint32_t refused = atomic_load(&run->refused);

		if (atomic_load(&run->ready) + refused < run->c.connections) {
			return false;
		}

		if (refused > 0) {
			run->begun = true;
			atomic_store(&run->stop, true);
			atomic_store(&run->go, true);
		} else {
			begin(run);
		}
	}

	if (run->iv.out != NULL && now_us(run, &now) && now >= run->iv.due_us) {
		gather(run);
		bench_interval_tick(&run->iv, now);
	}

	return atomic_load(&run->running) == 0;
}

static bool add_counts(bench_report_t *r, const worker_t *w)
{
	bench_cons_report_t *p = &r->cons;
	const bench_cons_report_t *k = &w->check.counts;

	r->messages += w->messages;
	r->transactions += w->batches;
	p->batches += w->batches;
	p->acks += w->acks;
	p->value_bytes += w->value_bytes;
	p->backlog += w->backlog;
	p->sources = k->sources > p->sources ? k->sources : p->sources;
	p->redelivered += k->redelivered;
	p->topic_gaps += k->topic_gaps;
	p->topic_repeats += k->topic_repeats;
	p->time_back += k->time_back;
	p->txn_breaks += k->txn_breaks;
	p->foreign += k->foreign;
	p->source_gaps += k->source_gaps;
	p->source_back += k->source_back;
	p->sources_full += k->sources_full;
	p->ended += k->ended;
	p->lost += k->lost;
	p->stalls += k->stalls;
	return bench_hist_add(&r->latency, &w->hist) == RR_OK &&
	       bench_hist_add(&r->e2e, &w->e2e) == RR_OK;
}

/* The first failed check by name, for the line on stderr. */
static void print_failures(const bench_cons_report_t *p)
{
	static const struct {
		const char *what;
		size_t offset;
	} checks[] = {
	    {"topic sequences skipped", offsetof(bench_cons_report_t, topic_gaps)},
	    {"messages at or below the topic sequence before",
		 offsetof(bench_cons_report_t, topic_repeats)},
	    {"messages committed before the one before", offsetof(bench_cons_report_t, time_back)},
	    {"transactions that overlap", offsetof(bench_cons_report_t, txn_breaks)},
	    {"values without a sound publish header", offsetof(bench_cons_report_t, foreign)},
	    {"publish sequences skipped", offsetof(bench_cons_report_t, source_gaps)},
	    {"messages at or below the publish sequence before",
		 offsetof(bench_cons_report_t, source_back)},
	    {"messages of more publish connections than the source table holds",
		 offsetof(bench_cons_report_t, sources_full)},
	    {"subscriptions the server ended", offsetof(bench_cons_report_t, ended)},
	    {"consumer connections that failed", offsetof(bench_cons_report_t, lost)},
	    {"consumers that got no message for --idle", offsetof(bench_cons_report_t, stalls)}};

	for (size_t i = 0; i < sizeof(checks) / sizeof(checks[0]); i++) {
		uint64_t v = 0;

		memcpy(&v, (const char *) p + checks[i].offset, sizeof(v));

		if (v > 0) {
			fprintf(stderr, "rr_bench: %" PRIu64 " %s\n", v, checks[i].what);
		}
	}
}

rr_status_t bench_consume_finish(bench_consume_run_t *run, bench_report_t *r)
{
	bench_sample_t after;
	rrc_status_t first = RRC_OK;
	int server_error = 0;

	for (uint32_t i = 0; i < run->started; i++) {
		if (rr_thread_join(&run->workers[i].thread, NULL) != RR_OK) {
			atomic_store(&run->failed, true);
		}
	}

	run->started = 0;

	rr_status_t st = bench_sample_take(&after);

	memset(r, 0, sizeof(*r));

	if (st == RR_OK && !run->begun) {
		run->before = after;
	}

	for (uint32_t i = 0; st == RR_OK && i < run->c.connections; i++) {
		const worker_t *w = &run->workers[i];

		if (!add_counts(r, w)) {
			st = RR_ERR_LIMIT;
		}

		if (first == RRC_OK && w->first_error != RRC_OK) {
			first = w->first_error;
			server_error = w->first_server_error;
		}
	}

	if (st == RR_OK) {
		if (run->iv.out != NULL) {
			gather(run);
			bench_interval_end(&run->iv, after.mono_us);
		}

		const bench_consume_t *c = &run->c;

		r->cons.connections = c->connections;
		r->cons.ack_every = c->ack_every;
		r->cons.batch_max = c->batch_max;
		r->cons.batch_bytes = c->batch_bytes;
		bench_report_add(r, &run->before, &after);
	}

	if (st == RR_OK && atomic_load(&run->failed)) {
		st = RR_ERR_IO;
	}

	uint32_t refused = atomic_load(&run->refused);

	if (refused > 0) {
		fprintf(stderr,
		        "rr_bench: %u of %u consumers could not open, the first with: ", (unsigned) refused,
		        (unsigned) run->c.connections);

		if (first == RRC_ERR_SERVER) {
			fprintf(stderr, "server error code %d\n", server_error);
		} else {
			fprintf(stderr, "%s\n", rrc_strerror(first));
		}

		free_run(run);
		return st == RR_OK ? RR_ERR_IO : st;
	}

	if (first == RRC_ERR_ENDED || first == RRC_ERR_SERVER) {
		fprintf(stderr, "rr_bench: a consumer ended, the first with server error code %d\n",
		        server_error);
	} else if (first != RRC_OK) {
		fprintf(stderr, "rr_bench: a consumer ended, the first with: %s\n", rrc_strerror(first));
	}

	print_failures(&r->cons);
	free_run(run);
	return st;
}
