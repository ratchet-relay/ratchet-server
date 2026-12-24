/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/limits.h"
#include "ratchet/core/log.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/server/server.h"
#include "ratchet/txn/flusher.h"
#include "server_index_internal.h"
#include "server_state_internal.h"

bool rr_srvgroup_kind_timed(uint8_t kind)
{
	return kind == RR_TXLOG_PREPARE || kind == RR_TXLOG_COMMIT || kind == RR_TXLOG_ABORT;
}

void rr_srvgroup_stamp_seen(rr_server_group_t *g, uint8_t kind, const uint8_t *payload, size_t len)
{
	if (!rr_srvgroup_kind_timed(kind)) {
		return;
	}

	rr_txn_reader_t r;

	if (rr_txn_reader_open(payload, len, &r) == RR_OK && r.commit_ts_us > g->stamp.last_us) {
		g->stamp.last_us = r.commit_ts_us;
	}
}

typedef struct fill_ctx {
	const rr_txn_payload_t *payload;
} fill_ctx_t;

static rr_status_t fill_payload(void *ctx, uint8_t *out, size_t len)
{
	const fill_ctx_t *f = ctx;
	size_t written = 0;

	return rr_txn_payload_encode(f->payload, out, len, &written);
}

rr_status_t rr_server_commit(rr_server_t *srv, uint32_t group_id, const rr_txn_payload_t *payload,
                             uint64_t *index)
{
	rr_server_group_t *g = rr_server_group_find_data(srv, group_id);

	if (g == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	if (!rr_consensus_is_leader(g->consensus)) {
		return RR_ERR_DENIED;
	}

	if (rr_server_queue_room(srv) == 0) {
		return RR_ERR_NOMEM;
	}

	rr_txn_payload_t p = *payload;
	size_t size = 0;
	rr_status_t st = rr_txn_stamp_next(&g->stamp, &p.commit_ts_us);

	if (st == RR_OK) {
		st = rr_txn_payload_size(&p, &size);
	}

	if (st != RR_OK) {
		return st;
	}

	fill_ctx_t fc = {.payload = &p};

	return rr_srvfull_propose(g, RR_TXLOG_COMMIT, size, fill_payload, &fc, index);
}

typedef struct encoded_ctx {
	uint64_t producer_id;
	uint64_t txn_seq;
	uint64_t commit_ts_us;
	uint32_t msg_count;
	const uint8_t *msgs;
	size_t msgs_len;
} encoded_ctx_t;

static rr_status_t fill_encoded(void *ctx, uint8_t *out, size_t len)
{
	const encoded_ctx_t *e = ctx;

	if (len != RR_TXN_PAYLOAD_FIXED_BYTES + e->msgs_len) {
		return RR_ERR_INVALID;
	}

	rr_txn_payload_head_encode(out, e->msg_count, e->producer_id, e->txn_seq, e->commit_ts_us);

	if (e->msgs_len > 0) {
		memcpy(out + RR_TXN_PAYLOAD_FIXED_BYTES, e->msgs, e->msgs_len);
	}

	return RR_OK;
}

rr_status_t rr_srvgroup_commit(rr_server_group_t *g, uint64_t producer_id, uint64_t txn_seq,
                               uint32_t msg_count, const uint8_t *msgs, size_t msgs_len,
                               uint64_t *index)
{
	if (!rr_consensus_is_leader(g->consensus)) {
		return RR_ERR_DENIED;
	}

	if (msgs_len > RR_TXN_ENTRY_MAX_BYTES - RR_TXN_PAYLOAD_FIXED_BYTES) {
		return RR_ERR_INVALID;
	}

	if (rr_server_queue_room(g->srv) == 0) {
		return RR_ERR_NOMEM;
	}

	encoded_ctx_t e = {.producer_id = producer_id,
	                   .txn_seq = txn_seq,
	                   .msg_count = msg_count,
	                   .msgs = msgs,
	                   .msgs_len = msgs_len};
	rr_status_t st = rr_txn_stamp_next(&g->stamp, &e.commit_ts_us);

	if (st != RR_OK) {
		return st;
	}

	return rr_srvfull_propose(g, RR_TXLOG_COMMIT, RR_TXN_PAYLOAD_FIXED_BYTES + msgs_len,
	                          fill_encoded, &e, index);
}

typedef struct prepare_ctx {
	uint8_t owner[RR_PRINCIPAL_HASH_BYTES];
	uint64_t producer_id;
	uint64_t txn_seq;
	uint64_t commit_ts_us;
	uint32_t msg_count;
	const uint8_t *msgs;
	size_t msgs_len;
} prepare_ctx_t;

static rr_status_t fill_prepare(void *ctx, uint8_t *out, size_t len)
{
	const prepare_ctx_t *p = ctx;
	size_t head = rr_txn_prepare_head_encode(out, p->msg_count, p->producer_id, p->txn_seq,
	                                         p->commit_ts_us, p->owner);

	if (len != head + p->msgs_len) {
		return RR_ERR_INVALID;
	}

	if (p->msgs_len > 0) {
		memcpy(out + head, p->msgs, p->msgs_len);
	}

	return RR_OK;
}

rr_status_t rr_srvgroup_prepare(rr_server_group_t *g, const char *principal, uint64_t producer_id,
                                uint64_t txn_seq, uint32_t msg_count, const uint8_t *msgs,
                                size_t msgs_len, uint64_t *index)
{
	size_t plen = principal == NULL ? 0 : strlen(principal);

	if (plen == 0 || msgs_len > RR_TXN_ENTRY_MAX_BYTES ||
	    RR_TXN_PAYLOAD_FIXED_BYTES + RR_PRINCIPAL_HASH_BYTES + msgs_len > RR_TXN_ENTRY_MAX_BYTES) {
		return RR_ERR_INVALID;
	}

	if (!rr_consensus_is_leader(g->consensus)) {
		return RR_ERR_DENIED;
	}

	if (rr_server_queue_room(g->srv) == 0) {
		return RR_ERR_NOMEM;
	}

	prepare_ctx_t p = {.producer_id = producer_id,
	                   .txn_seq = txn_seq,
	                   .msg_count = msg_count,
	                   .msgs = msgs,
	                   .msgs_len = msgs_len};
	rr_status_t st = rr_principal_hash((const uint8_t *) principal, plen, p.owner);

	if (st == RR_OK) {
		st = rr_txn_stamp_next(&g->stamp, &p.commit_ts_us);
	}

	if (st != RR_OK) {
		return st;
	}

	return rr_srvfull_propose(g, RR_TXLOG_PREPARE,
	                          RR_TXN_PAYLOAD_FIXED_BYTES + RR_PRINCIPAL_HASH_BYTES + msgs_len,
	                          fill_prepare, &p, index);
}

typedef struct decide_ctx {
	uint64_t producer_id;
	uint64_t txn_seq;
	uint64_t commit_ts_us;
	uint64_t prepare_index;
} decide_ctx_t;

static rr_status_t fill_decision(void *ctx, uint8_t *out, size_t len)
{
	const decide_ctx_t *d = ctx;

	if (len != RR_TXN_DECISION_BYTES) {
		return RR_ERR_INVALID;
	}

	rr_txn_decision_encode(out, d->producer_id, d->txn_seq, d->commit_ts_us, d->prepare_index);
	return RR_OK;
}

rr_status_t rr_srvgroup_decide(rr_server_group_t *g, bool commit, uint64_t prepare_index,
                               uint64_t producer_id, uint64_t txn_seq, uint64_t *index)
{
	if (!rr_consensus_is_leader(g->consensus)) {
		return RR_ERR_DENIED;
	}

	if (rr_server_queue_room(g->srv) == 0) {
		return RR_ERR_NOMEM;
	}

	decide_ctx_t d = {
	    .producer_id = producer_id, .txn_seq = txn_seq, .prepare_index = prepare_index};
	rr_status_t st = rr_txn_stamp_next(&g->stamp, &d.commit_ts_us);

	if (st != RR_OK) {
		return st;
	}

	return rr_srvfull_propose(g, commit ? RR_TXLOG_COMMIT : RR_TXLOG_ABORT, RR_TXN_DECISION_BYTES,
	                          fill_decision, &d, index);
}

rr_status_t rr_server_commit_encoded(rr_server_t *srv, uint32_t group_id, uint64_t producer_id,
                                     uint64_t txn_seq, uint32_t msg_count, const uint8_t *msgs,
                                     size_t msgs_len, uint64_t *index)
{
	rr_server_group_t *g = rr_server_group_find_data(srv, group_id);

	if (g == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	return rr_srvgroup_commit(g, producer_id, txn_seq, msg_count, msgs, msgs_len, index);
}

rr_status_t rr_server_prepare_encoded(rr_server_t *srv, uint32_t group_id, const char *principal,
                                      uint64_t producer_id, uint64_t txn_seq, uint32_t msg_count,
                                      const uint8_t *msgs, size_t msgs_len, uint64_t *index)
{
	rr_server_group_t *g = rr_server_group_find_data(srv, group_id);

	if (g == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	return rr_srvgroup_prepare(g, principal, producer_id, txn_seq, msg_count, msgs, msgs_len,
	                           index);
}

rr_status_t rr_server_decide(rr_server_t *srv, uint32_t group_id, bool commit,
                             uint64_t prepare_index, uint64_t producer_id, uint64_t txn_seq,
                             uint64_t *index)
{
	rr_server_group_t *g = rr_server_group_find_data(srv, group_id);

	if (g == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	return rr_srvgroup_decide(g, commit, prepare_index, producer_id, txn_seq, index);
}

/* A log that failed a write or sync takes no more entries: the group must not run on it. */
static rr_status_t log_check(const struct rr_server *srv, const rr_server_group_t *g)
{
	if (!rr_flusher_failed(g->flusher)) {
		return RR_OK;
	}

	RR_LOG_ERROR("the transaction log of a group failed a write or sync and takes no more entries "
	             "on this node (group = %u, txlog_dir = %s)",
	             (unsigned) g->id, srv->cfg.global.txlog_dir);
	return RR_ERR_IO;
}

/* Tick the consensus of g, then let the next synced mark record how far it committed. */
static rr_status_t tick_consensus(rr_server_group_t *g)
{
	rr_status_t st = rr_consensus_tick(g->consensus);

	if (st == RR_OK) {
		rr_flusher_note_committed(g->flusher, rr_consensus_commit_index(g->consensus));
	}

	return st;
}

/*
 * Raft thread, after the writers of g were polled: a stall waits for space or memory, any other
 * writer failure holds the group out. The writer logged the run it failed on.
 */
static rr_status_t writer_check(struct rr_server *srv, rr_server_group_t *g, rr_status_t st)
{
	rr_srvsegfull_tick(g);

	rr_status_t why = RR_OK;
	uint64_t since = 0;

	if (st == RR_OK || (rr_apply_writers_stalled(g->replay.apply, &why, &since) && st == why)) {
		return RR_OK;
	}

	RR_LOG_ERROR("a writer of the topic segments of group %s failed, status %d. The group is held "
	             "out on this node until rrd restarts: fix the cause and restart rrd, or repair "
	             "this copy as a lost copy (group id = %u, data_dir = %s)",
	             rr_server_group_name(srv, g->id), (int) st, (unsigned) g->id,
	             srv->cfg.global.data_dir);
	return rr_server_group_fail(g, RR_ERR_IO, false);
}

static rr_status_t tick_group(struct rr_server *srv, rr_server_group_t *g)
{
#ifdef RR_TEST_HOOKS
	uint32_t id = g->id;

	if (atomic_compare_exchange_strong(&srv->test_fail, &id, 0u)) {
		return (rr_status_t) atomic_load(&srv->test_fail_st);
	}
#endif

	rr_status_t st = log_check(srv, g);

	if (st != RR_OK) {
		return st;
	}

	rr_srvfull_tick(g);
	st = tick_consensus(g);

	if (st != RR_OK) {
		return st;
	}

	rr_srvtomb_hold_tick(g);

#ifdef RR_TEST_HOOKS
	if (atomic_load(&srv->test_writer_hold) || srv->test_real_threads) {
		st = rr_apply_store_poll(g->replay.apply);
	} else {
		st = rr_apply_store_drain(g->replay.apply);
	}
#else
	st = rr_apply_store_poll(g->replay.apply);
#endif

	return writer_check(srv, g, st);
}

rr_status_t rr_server_tick(rr_server_t *srv)
{
#ifdef RR_TEST_HOOKS
	rr_server_test_probe_answer(srv);
#endif

	rr_srvhealth_tick(srv);

	rr_status_t st = rr_server_net_pump(srv);

	for (rr_server_group_t *g = srv->groups; g != NULL && st == RR_OK; g = g->next) {
		if (g->failed == RR_OK) {
			st = rr_server_group_fail(g, tick_group(srv, g), true);
		}
	}

	if (st == RR_OK) {
		st = log_check(srv, &srv->cluster);
	}

	if (st == RR_OK) {
		rr_srvfull_tick(&srv->cluster);
		st = tick_consensus(&srv->cluster);
	}

	if (st == RR_OK) {
		rr_srvidx_tick(srv);
		rr_server_group_close_failed(srv);
	}

	if (st == RR_OK) {
		for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
			rr_srvleader_watch(g);
		}

		rr_srvleader_watch(&srv->cluster);
	}

	if (st == RR_OK) {
		st = rr_server_acl_save(srv);
	}

	if (st == RR_OK) {
		st = rr_server_group_tick(srv);
	}

	if (st == RR_OK) {
		rr_srvsub_acl_check(srv);
		rr_server_clients_pump(srv);
		rr_srvfound_tick(srv);

		if (srv->cluster.consensus != NULL) {
			rr_srvread_tick(&srv->cluster, srv->twait_head != NULL);
			rr_srvtwait_tick(srv);
		}

		for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
			rr_srvlease_fence_check(g);
			rr_srvread_tick(g, g->sub_wait_head != NULL);
			rr_srvsub_wait_tick(g);
			rr_srvsub_reconcile(g);
			rr_srvsub_wake(g);
			rr_srvcur_tick(g);
			rr_srvlease_tick(g);
		}

		rr_srvextl_tick(srv);
		rr_srvhealth_report_tick(srv);
		rr_srvmember_tick(srv);
		rr_srvfounding_tick(srv);

		for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
			rr_srvmember_reconcile_tick(g);
			rr_srvtopic_follow_tick(g);
		}

		rr_srvfresh_tick(srv);
		rr_srvmask_tick(srv);
		rr_srvext_state_tick(srv);
		rr_srvreload_tick(srv);

		for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
			rr_srvret_tick(g);
		}

		st = rr_server_checkpoint_tick(srv);
	}

	return st;
}

int rr_server_is_leader(const rr_server_t *srv, uint32_t group_id)
{
	const rr_server_group_t *g = rr_server_group_find_const(srv, group_id);

	return g != NULL ? rr_consensus_is_leader(g->consensus) : 0;
}

uint64_t rr_server_term(const rr_server_t *srv, uint32_t group_id)
{
	const rr_server_group_t *g = rr_server_group_find_const(srv, group_id);

	return g != NULL ? rr_consensus_term(g->consensus) : 0;
}

uint64_t rr_server_applied_index(const rr_server_t *srv, uint32_t group_id)
{
	const rr_server_group_t *g = rr_server_group_find_const(srv, group_id);

	return g != NULL ? rr_consensus_applied_index(g->consensus) : 0;
}

uint64_t rr_server_written_index(const rr_server_t *srv, uint32_t group_id)
{
	const rr_server_group_t *g = rr_server_group_find_const(srv, group_id);

	return g != NULL && g->replay.apply != NULL ? rr_apply_written_index(g->replay.apply) : 0;
}
