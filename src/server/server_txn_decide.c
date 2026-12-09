/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/platform/clock.h"
#include "ratchet/server/server.h"
#include "server_client_internal.h"
#include "server_clock_internal.h"

/* The age scan and the warning run at most once per this many microseconds. */
#define SCAN_US 1000000ull
#define WARN_US 60000000ull

/* Most aborts that the age limit proposes in one scan. */
#define AGE_ABORT_BATCH 16u

bool rr_srvprepared_room(const rr_server_group_t *g, uint64_t payload_bytes)
{
	const rr_global_config_t *c = &g->srv->cfg.global;
	uint64_t count = rr_apply_prepared_count(g->replay.apply) + g->prepare_pending_count;
	uint64_t bytes = rr_apply_prepared_bytes(g->replay.apply) + g->prepare_pending_bytes;

	return count < c->prepared_txn_max_count && bytes + payload_bytes <= c->prepared_txn_max_bytes;
}

void rr_srvprepared_release(const client_req_t *req)
{
	if (req->wait_kind != RR_SRVCL_WAIT_PREPARE) {
		return;
	}

	req->group->prepare_pending_count--;
	req->group->prepare_pending_bytes -= req->pending_bytes;
}

static bool may_decide(struct rr_server *srv, const client_req_t *req,
                       const rr_prepared_info_t *info)
{
	uint8_t owner[RR_PRINCIPAL_HASH_BYTES];

	if (rr_principal_hash((const uint8_t *) req->principal, strlen(req->principal), owner) ==
	        RR_OK &&
	    memcmp(owner, info->owner, sizeof(owner)) == 0) {
		return true;
	}

	return rr_server_authorize(srv, req->principal, "*", RR_ACL_ADMIN);
}

static bool may_read_outcome(rr_server_group_t *g, const client_req_t *req, uint64_t prepare_index)
{
	if (rr_apply_decided_owned_by(g->replay.apply, prepare_index, (const uint8_t *) req->principal,
	                              strlen(req->principal))) {
		return true;
	}

	return rr_server_authorize(g->srv, req->principal, "*", RR_ACL_ADMIN);
}

/* Reply for a transaction whose outcome is known. */
static void reply_outcome(struct rr_server *srv, client_req_t *req, bool commit,
                          rr_txn_outcome_t outcome, uint32_t request_id, uint64_t index)
{
	if (commit && outcome == RR_TXN_OUTCOME_COMMITTED) {
		rr_net_commit_ok_t ok = {request_id, index};

		rr_net_commit_ok_encode(&ok, req->reply->body);
		req->reply->type = RR_NET_FRAME_COMMIT_OK;
		req->reply->len = RR_NET_COMMIT_OK_BYTES;
		rr_srvcl_complete(srv, req);
	} else if (!commit && outcome == RR_TXN_OUTCOME_ABORTED) {
		rr_net_rollback_ok_encode(request_id, req->reply->body);
		req->reply->type = RR_NET_FRAME_ROLLBACK_OK;
		req->reply->len = RR_NET_ROLLBACK_OK_BYTES;
		rr_srvcl_complete(srv, req);
	} else {
		rr_srvtxn_reply_error(srv, req, request_id,
		                      commit ? RR_NET_ERR_TXN_ABORTED : RR_NET_ERR_TXN_COMMITTED);
	}
}

void rr_srvdecide_handle(struct rr_server *srv, client_req_t *req, bool commit,
                         const uint8_t id[RR_NET_TXN_ID_BYTES], uint32_t request_id)
{
	uint32_t group = 0;
	uint64_t prepare_index = 0;
	rr_prepared_info_t info;
	rr_txn_outcome_t outcome;

	rr_net_txn_id_split(id, &group, &prepare_index);

	rr_server_group_t *g = rr_server_group_find_data(srv, group);

	if (g == NULL) {
		rr_srvtxn_reply_error(srv, req, request_id, RR_NET_ERR_TXN_UNKNOWN);
		return;
	}

	if (!rr_consensus_is_leader(g->consensus)) {
		rr_srvcl_redirect_group(g, request_id, req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (rr_apply_prepared_find(g->replay.apply, prepare_index, &info) != RR_OK) {
		/* The outcome of a decided id goes only to its owner or an admin: others see "unknown". */
		if (rr_apply_decided_find(g->replay.apply, prepare_index, &outcome) == RR_OK &&
		    may_read_outcome(g, req, prepare_index)) {
			reply_outcome(srv, req, commit, outcome, request_id, 0);
		} else {
			rr_srvtxn_reply_error(srv, req, request_id, RR_NET_ERR_TXN_UNKNOWN);
		}

		return;
	}

	if (!may_decide(srv, req, &info)) {
		rr_srvtxn_reply_error(srv, req, request_id, RR_NET_ERR_DENIED);
		return;
	}

	uint64_t index = 0;
	rr_status_t st =
	    rr_srvgroup_decide(g, commit, prepare_index, info.producer_id, info.txn_seq, &index);

	if (st == RR_ERR_DENIED) {
		rr_srvcl_redirect_group(g, request_id, req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (st != RR_OK) {
		rr_srvtxn_reply_error(srv, req, request_id,
		                      st == RR_ERR_NOMEM || st == RR_ERR_TIMEOUT ? RR_NET_ERR_BUSY
		                                                                 : RR_NET_ERR_INTERNAL);
		return;
	}

	rr_srvtxn_wait(g, req, request_id, index);
	req->wait_kind = RR_SRVCL_WAIT_DECIDE;
	req->txn_index = prepare_index;
}

void rr_srvdecide_answer(struct rr_server *srv, client_req_t *req)
{
	rr_txn_outcome_t outcome;
	bool commit = req->type == RR_NET_FRAME_COMMIT;

	/* Another decision may have won the race: the decided table holds the true outcome. */
	if (rr_apply_decided_find(req->group->replay.apply, req->txn_index, &outcome) != RR_OK) {
		rr_srvtxn_reply_error(srv, req, req->request_id, RR_NET_ERR_TXN_UNKNOWN);
		return;
	}

	reply_outcome(srv, req, commit, outcome, req->request_id, req->index);
}

static uint64_t realtime_us(void)
{
	uint64_t now = 0;

	return rr_clock_realtime_us(&now) == RR_OK ? now : 0;
}

/* The leader aborts prepared transactions that are older than prepared_txn_max_age. */
static void abort_old(rr_server_group_t *g, uint64_t wall_us)
{
	uint64_t max_age_us = g->srv->cfg.global.prepared_txn_max_age_ms * 1000ull;
	uint64_t applied = rr_consensus_applied_index(g->consensus);
	unsigned proposed = 0;

	if (max_age_us == 0 || g->age_abort_index > applied) {
		return;
	}

	for (size_t i = 0; i < rr_apply_prepared_count(g->replay.apply) && proposed < AGE_ABORT_BATCH;
	     i++) {
		rr_prepared_info_t info;
		uint64_t index = 0;

		if (rr_apply_prepared_at(g->replay.apply, i, &info) != RR_OK ||
		    wall_us < info.prepare_ts_us || wall_us - info.prepare_ts_us <= max_age_us) {
			continue;
		}

		if (rr_srvgroup_decide(g, false, info.index, info.producer_id, info.txn_seq, &index) !=
		    RR_OK) {
			return;
		}

		g->age_abort_index = index;
		proposed++;
		RR_LOG_WARN("aborted prepared transaction %u:%llu: older than prepared_txn_max_age "
		            "(prepared_txn_max_age = %llu ms)",
		            (unsigned) g->id, (unsigned long long) info.index,
		            (unsigned long long) g->srv->cfg.global.prepared_txn_max_age_ms);
	}
}

void rr_srvprepared_tick(rr_server_group_t *g)
{
	uint64_t now = 0;
	rr_prepared_info_t info;

	if (rr_srvclock_us(&now) != RR_OK || now - g->prepared_scan_us < SCAN_US ||
	    rr_apply_prepared_count(g->replay.apply) == 0) {
		return;
	}

	g->prepared_scan_us = now;

	uint64_t wall = realtime_us();

	if (rr_apply_prepared_at(g->replay.apply, 0, &info) == RR_OK && wall > info.prepare_ts_us &&
	    now - g->prepared_warn_us >= WARN_US) {
		g->prepared_warn_us = now;
		RR_LOG_WARN(
		    "%llu prepared transactions pin the log, the oldest is %u:%llu and is %llu s old "
		    "(prepared_txn_max_age = %llu ms)",
		    (unsigned long long) rr_apply_prepared_count(g->replay.apply), (unsigned) g->id,
		    (unsigned long long) info.index,
		    (unsigned long long) ((wall - info.prepare_ts_us) / 1000000ull),
		    (unsigned long long) g->srv->cfg.global.prepared_txn_max_age_ms);
	}

	if (rr_consensus_is_leader(g->consensus)) {
		abort_old(g, wall);
	}
}
