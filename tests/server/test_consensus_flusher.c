/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/consensus/consensus.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/txn_payload.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/cond.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/storage/txlog.h"
#include "ratchet/txn/flusher.h"
#include "ratchet/txn/stamp.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR_NAME "test_consensus_flusher.d"
#define GROUP 1u
#define COMMITS 300u
#define NODE_ID 1

/* The Raft thread is the test thread. The flusher thread is real and owns the log. */
typedef struct env {
	rr_flusher_t *flusher;
	uint64_t applied_commits;
	uint64_t last_index;
	uint64_t last_ts;
	uint64_t last_seq;
	int order_ok;
	uint64_t term;
	int32_t vote;
} env_t;

static void on_flushed(rr_flush_req_t *req, rr_status_t st)
{
	RR_UNUSED(st);
	rr_free(req);
}

static rr_status_t env_write(void *ctx, const rr_consensus_entry_t *e)
{
	env_t *env = ctx;
	rr_flush_req_t *req = RR_NEW(RR_MEM_TXN, rr_flush_req_t);

	if (req == NULL) {
		return RR_ERR_NOMEM;
	}

	req->kind = e->kind;
	req->term = e->term;
	req->payload = e->payload;
	req->payload_len = e->payload_len;
	req->expected_index = e->index;
	req->done = on_flushed;

	rr_status_t st = rr_flusher_submit(env->flusher, req);

	if (st != RR_OK) {
		rr_free(req);
	}

	return st;
}

static rr_status_t env_wait_synced(void *ctx, uint64_t index)
{
	env_t *env = ctx;

	return rr_flusher_wait_synced(env->flusher, index);
}

static uint64_t env_synced_index(void *ctx)
{
	env_t *env = ctx;

	return rr_flusher_synced_index(env->flusher);
}

static rr_status_t env_apply(void *ctx, const rr_consensus_entry_t *e, bool may_keep, bool *kept)
{
	env_t *env = ctx;

	RR_UNUSED(may_keep);
	*kept = false;

	if (e->index != env->last_index + 1) {
		env->order_ok = 0;
	}

	env->last_index = e->index;

	if (e->kind != RR_TXLOG_COMMIT) {
		return RR_OK;
	}

	rr_txn_reader_t r;

	if (rr_txn_reader_open(e->payload, e->payload_len, &r) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	if (r.commit_ts_us < env->last_ts || r.txn_seq != env->last_seq + 1) {
		env->order_ok = 0;
	}

	env->last_ts = r.commit_ts_us;
	env->last_seq = r.txn_seq;
	env->applied_commits++;

	return RR_OK;
}

static rr_status_t env_persist(void *ctx, uint64_t term, int32_t vote)
{
	env_t *env = ctx;

	env->term = term;
	env->vote = vote;

	return RR_OK;
}

static uint64_t env_clock(void *ctx)
{
	uint64_t now = 0;

	RR_UNUSED(ctx);

	if (rr_clock_realtime_us(&now) != RR_OK) {
		return 0;
	}

	return now;
}

typedef struct proposal {
	rr_txn_payload_t payload;
	rr_txn_msg_t msg;
} proposal_t;

static rr_status_t fill_payload(void *ctx, uint8_t *out, size_t len)
{
	const proposal_t *p = ctx;
	size_t written = 0;

	return rr_txn_payload_encode(&p->payload, out, len, &written);
}

static rr_status_t unlink_visit(const char *name, void *ctx)
{
	char path[256];

	RR_UNUSED(ctx);
	snprintf(path, sizeof(path), "%s/%s", DIR_NAME, name);

	return rr_file_unlink(path);
}

static void clean(void)
{
	if (rr_dir_list(DIR_NAME, unlink_visit, NULL) == RR_OK) {
		rr_dir_remove(DIR_NAME);
	}
}

static void pause_ms(uint64_t ms)
{
	rr_mutex_t mu;
	rr_cond_t cv;

	if (rr_mutex_init(&mu) != RR_OK || rr_cond_init(&cv) != RR_OK) {
		return;
	}

	if (rr_mutex_lock(&mu) == RR_OK) {
		rr_status_t st = rr_cond_timedwait(&cv, &mu, ms);

		RR_UNUSED(st);
		st = rr_mutex_unlock(&mu);
		RR_UNUSED(st);
	}

	rr_cond_destroy(&cv);
	rr_mutex_destroy(&mu);
}

/* Tick until done() holds or five seconds pass. */
static int run_until(rr_consensus_t *c, const env_t *env, uint64_t applied_commits)
{
	uint64_t start = env_clock(NULL);

	while (env->applied_commits < applied_commits) {
		if (rr_consensus_tick(c) != RR_OK) {
			return 1;
		}

		if (!rr_consensus_pending(c)) {
			pause_ms(1);
		}

		if (env_clock(NULL) - start > 5000000u) {
			return 1;
		}
	}

	return 0;
}

static int test_propose_and_commit(void)
{
	clean();

	env_t env = {0};
	rr_txlog_config_t lcfg = {0};
	rr_txlog_t *log = NULL;
	rr_flusher_config_t fcfg = {0};
	rr_consensus_config_t ccfg = {0};
	rr_consensus_t *c = NULL;
	rr_txn_stamp_t stamp;
	proposal_t p;

	lcfg.dir = DIR_NAME;
	lcfg.group_id = GROUP;
	CHECK(rr_txlog_open(&lcfg, &log) == RR_OK);

	fcfg.log = log;
	CHECK(rr_flusher_start(&fcfg, &env.flusher) == RR_OK);

	rr_consensus_init();
	env.order_ok = 1;
	env.vote = -1;
	ccfg.node_id = NODE_ID;
	ccfg.vote = -1;
	ccfg.ops.write = env_write;
	ccfg.ops.wait_synced = env_wait_synced;
	ccfg.ops.synced_index = env_synced_index;
	ccfg.ops.apply = env_apply;
	ccfg.ops.persist = env_persist;
	ccfg.ops.monotonic_us = env_clock;
	ccfg.ops.ctx = &env;
	CHECK(rr_consensus_create(&ccfg, &c) == RR_OK && rr_consensus_start(c) == RR_OK);

	CHECK(rr_consensus_tick(c) == RR_OK);
	CHECK(rr_consensus_is_leader(c) && env.term == 1);
	CHECK(env.last_index == 1 && rr_flusher_synced_index(env.flusher) == 1);

	rr_txn_stamp_init(&stamp, 0);
	memset(&p, 0, sizeof(p));
	p.msg.topic_id = 1;
	p.msg.rec.payload_tag = 5;
	memset(p.msg.rec.idem_key, 0x11, RR_IDEM_KEY_BYTES);
	p.msg.rec.value = (const uint8_t *) "payload";
	p.msg.rec.value_len = 7;
	p.payload.msgs = &p.msg;
	p.payload.msg_count = 1;
	p.payload.producer_id = 9;

	for (uint64_t i = 1; i <= COMMITS; i++) {
		size_t size = 0;
		uint64_t index = 0;

		p.payload.txn_seq = i;
		CHECK(rr_txn_stamp_next(&stamp, &p.payload.commit_ts_us) == RR_OK);
		CHECK(rr_txn_payload_size(&p.payload, &size) == RR_OK);
		CHECK(rr_consensus_propose(c, RR_TXLOG_COMMIT, size, fill_payload, &p, &index) == RR_OK);
		CHECK(index == i + 1);

		if (i % 50 == 0) {
			CHECK(rr_consensus_tick(c) == RR_OK);
		}
	}

	CHECK(run_until(c, &env, COMMITS) == 0);
	CHECK(env.order_ok && env.last_index == COMMITS + 1 && env.last_seq == COMMITS);
	CHECK(rr_consensus_applied_index(c) == COMMITS + 1);

	rr_consensus_destroy(c);
	rr_flusher_stop(env.flusher);

	CHECK(rr_txlog_last_index(log) == COMMITS + 1 && rr_txlog_synced_index(log) == COMMITS + 1);
	CHECK(rr_txlog_last_term(log) == 1);

	rr_txlog_buf_t buf = {0};
	rr_txlog_entry_t e;

	CHECK(rr_txlog_read(log, 1, &buf, &e) == RR_OK && e.kind == RR_TXLOG_NOOP);
	CHECK(rr_txlog_read(log, COMMITS + 1, &buf, &e) == RR_OK && e.kind == RR_TXLOG_COMMIT);
	rr_txlog_buf_free(&buf);
	rr_txlog_close(log);

	rr_mem_stats_t s;

	rr_mem_get_stats(RR_MEM_CONSENSUS, &s);
	CHECK(s.used_bytes == 0);

	return 0;
}

int main(void)
{
	int rc = test_propose_and_commit();

	clean();

	if (rc == 0) {
		puts("consensus_flusher ok");
	}

	return rc;
}
