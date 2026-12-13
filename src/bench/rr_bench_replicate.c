/* SPDX-License-Identifier: AGPL-3.0-only */

#include <inttypes.h>
#include <string.h>

#include "ratchet/format/topic_payload.h"
#include "ratchet/format/txn_payload.h"
#include "ratchet/net/net_stats.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/proc_stats.h"
#include "rr_bench.h"

/* A run fails when no node applies anything new for this long. */
#define STALL_US (60u * 1000000u)

/* How often the thread count of the process is read during the run. */
#define THREADS_EVERY_US 50000u

void bench_replicate_defaults(bench_replicate_t *c)
{
	memset(c, 0, sizeof(*c));
	c->followers = 2;
	c->count = 10000;
	c->seed = 1;
	c->message_bytes = 1024;
	c->batch = 1;
	c->inflight = 1;
}

rr_status_t bench_replicate_check(const bench_replicate_t *c)
{
	const char *bad = NULL;

	if (c->followers < BENCH_NODES_MIN - 1u || c->followers > BENCH_NODES_MAX - 1u) {
		bad = "--followers must be 2 to 4: founding needs 3 to 5 nodes here";
	} else if (c->inflight == 0 || c->inflight > BENCH_INFLIGHT_MAX) {
		bad = "--inflight must be 1 to 256";
	} else if (c->dir == NULL || c->certs == NULL) {
		bad = "--dir and --certs are required";
	}

	for (uint32_t i = 0; bad == NULL && i <= c->followers; i++) {
		if (c->ports[i] == 0) {
			bad = "--ports needs one port for each node: 1 + --followers";
		}
	}

	for (uint32_t i = c->followers + 1u; bad == NULL && i < BENCH_NODES_MAX; i++) {
		if (c->ports[i] != 0) {
			bad = "--ports has more ports than nodes: 1 + --followers";
		}
	}

	if (bad != NULL) {
		fprintf(stderr, "rr_bench: %s\n", bad);
		return RR_ERR_INVALID;
	}

	return RR_OK;
}

/* A transaction proposed and not yet applied on the leader. */
typedef struct pending {
	uint64_t index;
	uint64_t start_us;
} pending_t;

/* The state of one run: the bench thread owns all of it. */
typedef struct run {
	const bench_replicate_t *c;
	bench_cluster_t *cl;
	bench_report_t *r;
	int leader;
	uint32_t topic_id;
	uint32_t batch;
	rr_txn_msg_t *msgs;
	uint8_t *values;
	pending_t ring[BENCH_INFLIGHT_MAX];
	uint32_t ring_head;
	uint32_t ring_len;
	uint64_t sent; /* messages proposed */
	uint64_t txn_seq;
	uint64_t last_index;
	uint64_t threads_at_us;
	bench_interval_t iv;
} run_t;

/* Propose the next transaction on the leader. */
static rr_status_t propose(run_t *x)
{
	const bench_replicate_t *c = x->c;
	uint64_t left = c->count - x->sent;
	uint32_t n = left < x->batch ? (uint32_t) left : x->batch;

	for (uint32_t i = 0; i < n; i++) {
		uint8_t *value = x->values + (size_t) i * c->message_bytes;

		memset(&x->msgs[i], 0, sizeof(x->msgs[i]));
		bench_data_id(c->seed, x->sent + i, x->msgs[i].rec.idem_key);
		bench_data_value(c->seed, x->sent + i, value, c->message_bytes);
		x->msgs[i].topic_id = x->topic_id;
		x->msgs[i].rec.value = value;
		x->msgs[i].rec.value_len = c->message_bytes;
	}

	rr_txn_payload_t p = {
	    .producer_id = 1, .txn_seq = ++x->txn_seq, .msgs = x->msgs, .msg_count = n};
	uint64_t start = 0;
	uint64_t index = 0;
	rr_status_t st = rr_clock_monotonic_us(&start);

	if (st != RR_OK) {
		return st;
	}

	st = rr_server_commit(x->cl->srv[x->leader], RR_GROUP_DEFAULT_ID, &p, &index);

	if (st != RR_OK) {
		fprintf(stderr, "rr_bench: the commit of transaction %" PRIu64 " failed, status %d\n",
		        x->txn_seq, (int) st);
		return st;
	}

	pending_t *slot = &x->ring[(x->ring_head + x->ring_len) % BENCH_INFLIGHT_MAX];

	slot->index = index;
	slot->start_us = start;
	x->ring_len++;
	x->sent += n;
	x->last_index = index;
	x->r->messages += n;
	x->r->transactions++;
	return RR_OK;
}

/* Time the transactions that the leader applied. */
static void retire(run_t *x, uint64_t now)
{
	uint64_t applied = rr_server_applied_index(x->cl->srv[x->leader], RR_GROUP_DEFAULT_ID);
	bench_repl_report_t *p = &x->r->repl;

	while (x->ring_len > 0 && x->ring[x->ring_head].index <= applied) {
		uint64_t took = now - x->ring[x->ring_head].start_us;

		p->commits++;
		p->commit_total_us += took;
		p->commit_max_us = took > p->commit_max_us ? took : p->commit_max_us;
		bench_report_latency(x->r, &x->iv, took);
		x->ring_head = (x->ring_head + 1u) % BENCH_INFLIGHT_MAX;
		x->ring_len--;
	}
}

static rr_status_t count_threads(run_t *x, uint64_t now)
{
	rr_proc_stats_t ps;

	if (x->threads_at_us != 0 && now - x->threads_at_us < THREADS_EVERY_US) {
		return RR_OK;
	}

	x->threads_at_us = now;

	rr_status_t st = rr_proc_stats_get(&ps);

	if (st == RR_OK && ps.threads > x->r->repl.threads_max) {
		x->r->repl.threads_max = ps.threads;
	}

	return st;
}

static uint64_t applied_min(const bench_cluster_t *cl)
{
	uint64_t low = UINT64_MAX;

	for (uint32_t i = 0; i < cl->nodes; i++) {
		uint64_t a = rr_server_applied_index(cl->srv[i], RR_GROUP_DEFAULT_ID);

		low = a < low ? a : low;
	}

	return low;
}

static uint64_t applied_sum(const bench_cluster_t *cl)
{
	uint64_t sum = 0;

	for (uint32_t i = 0; i < cl->nodes; i++) {
		sum += rr_server_applied_index(cl->srv[i], RR_GROUP_DEFAULT_ID);
	}

	return sum;
}

/* Propose with at most c->inflight pending, then tick until every node applied the last entry. */
static rr_status_t drive(run_t *x)
{
	uint64_t progress = applied_sum(x->cl);
	uint64_t progress_us = 0;
	rr_status_t st = rr_clock_monotonic_us(&progress_us);

	bench_interval_start(&x->iv, x->c->interval_out, x->c->interval_us, progress_us);

	while (st == RR_OK && (x->sent < x->c->count || applied_min(x->cl) < x->last_index)) {
		while (st == RR_OK && x->sent < x->c->count && x->ring_len < x->c->inflight) {
			st = propose(x);
		}

		if (st == RR_OK) {
			st = bench_cluster_tick(x->cl);
		}

		uint64_t now = 0;

		if (st == RR_OK) {
			st = rr_clock_monotonic_us(&now);
		}

		if (st == RR_OK) {
			st = count_threads(x, now);
		}

		if (st != RR_OK) {
			break;
		}

		retire(x, now);
		bench_interval_tick(&x->iv, now);

		uint64_t sum = applied_sum(x->cl);

		if (sum != progress) {
			progress = sum;
			progress_us = now;
		} else if (now - progress_us >= STALL_US) {
			fprintf(stderr,
			        "rr_bench: no node applied anything for %u s: the lowest applied index is "
			        "%" PRIu64 ", the last one proposed %" PRIu64 "\n",
			        STALL_US / 1000000u, applied_min(x->cl), x->last_index);
			st = RR_ERR_TIMEOUT;
		}
	}

	uint64_t end_us = 0;

	if (st == RR_OK) {
		st = rr_clock_monotonic_us(&end_us);
		bench_interval_end(&x->iv, end_us);
	}

	return st;
}

typedef struct repl_sample {
	bench_sample_t base;
	rr_net_stats_t net;
	rr_proc_stats_t proc;
	uint64_t thread_us;
} repl_sample_t;

static rr_status_t take(repl_sample_t *s)
{
	rr_net_stats_get(&s->net);

	rr_status_t st = rr_proc_stats_get(&s->proc);

	if (st == RR_OK) {
		st = rr_clock_thread_cpu_us(&s->thread_us);
	}

	return st == RR_OK ? bench_sample_take(&s->base) : st;
}

static void add(bench_report_t *r, const repl_sample_t *a, const repl_sample_t *b)
{
	bench_repl_report_t *p = &r->repl;

	bench_report_add(r, &a->base, &b->base);
	p->frames += b->net.frames - a->net.frames;
	p->frame_bytes += b->net.frame_bytes - a->net.frame_bytes;
	p->fragments += b->net.fragments - a->net.fragments;
	p->queue_peak = b->net.queue_peak;
	p->bench_cpu_us += b->thread_us - a->thread_us;
	p->ctx_voluntary += b->proc.ctx_voluntary - a->proc.ctx_voluntary;
	p->ctx_involuntary += b->proc.ctx_involuntary - a->proc.ctx_involuntary;
}

static rr_status_t measure(run_t *x, bench_replicate_end_t *end)
{
	static repl_sample_t before;
	static repl_sample_t after;
	rr_status_t st = take(&before);

	if (st == RR_OK) {
		st = drive(x);
	}

	if (st == RR_OK) {
		st = take(&after);
	}

	if (st == RR_OK) {
		add(x->r, &before, &after);
	}

	end->last_index = x->last_index;
	end->applied_min = applied_min(x->cl);

	if (st == RR_OK && end->applied_min < end->last_index) {
		fprintf(stderr,
		        "rr_bench: the run ended before every node applied index %" PRIu64
		        " (lowest %" PRIu64 ")\n",
		        end->last_index, end->applied_min);
		st = RR_ERR_TIMEOUT;
	}

	return st;
}

rr_status_t bench_replicate_run(const bench_replicate_t *c, bench_report_t *r,
                                bench_replicate_end_t *end)
{
	static bench_cluster_t cl;
	static run_t x;
	rr_config_t defaults;

	rr_config_defaults(&defaults);
	memset(r, 0, sizeof(*r));
	memset(end, 0, sizeof(*end));
	memset(&x, 0, sizeof(x));
	x.c = c;
	x.cl = &cl;
	x.r = r;
	x.batch = bench_txn_batch(c->message_bytes, c->batch, defaults.global.txn_max_bytes);
	x.msgs = rr_zalloc(RR_MEM_MISC, x.batch, sizeof(*x.msgs));
	x.values = rr_alloc(RR_MEM_MISC, (size_t) x.batch * c->message_bytes);

	rr_status_t st = x.msgs == NULL || x.values == NULL ? RR_ERR_NOMEM : RR_OK;

	if (st == RR_OK) {
		st = bench_cluster_start(&cl, c, &x.topic_id);
	}

	if (st == RR_OK) {
		end->voters = cl.voters;
		end->learners = cl.nodes - cl.voters;
		x.leader = bench_cluster_leader(&cl, RR_GROUP_DEFAULT_ID);
		st = x.leader >= 0 ? RR_OK : RR_ERR_DENIED;
	}

	if (st == RR_OK) {
		st = measure(&x, end);
	}

	bench_cluster_stop(&cl);
	rr_free(x.values);
	rr_free(x.msgs);
	return st;
}
