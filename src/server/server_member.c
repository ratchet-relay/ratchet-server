/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/platform/clock.h"
#include "ratchet/server/server.h"
#include "ratchet/txn/apply.h"
#include "ratchet/txn/flusher.h"
#include "server_state_internal.h"

rr_status_t rr_server_member_add(rr_server_t *srv, int32_t id, const char *host, uint16_t port,
                                 bool read_only)
{
	return rr_consensus_member_add(srv->cluster.consensus, id, host, port, read_only, 0);
}

rr_status_t rr_server_member_promote(rr_server_t *srv, int32_t id)
{
	return rr_consensus_member_promote(srv->cluster.consensus, id, 0);
}

rr_status_t rr_server_member_remove(rr_server_t *srv, int32_t id)
{
	return rr_consensus_member_remove(srv->cluster.consensus, id, 0);
}

bool rr_server_member_leads_group(rr_server_t *srv, int32_t id, uint32_t *group_id)
{
	const rr_apply_t *apply = srv->cluster.replay.apply;
	size_t count = rr_apply_group_count(apply);

	for (size_t i = 0; i < count; i++) {
		const rr_meta_group_t *row = rr_apply_group_at(apply, i);
		int32_t leader = 0;
		uint64_t term = 0;
		uint64_t age_us = 0;

		if (row != NULL && rr_srvhealth_group_leader(srv, row->id, &leader, &term, &age_us) &&
		    leader == id) {
			*group_id = row->id;
			return true;
		}
	}

	return false;
}

int rr_server_member_caught_up(const rr_server_t *srv, int32_t id)
{
	return rr_consensus_member_caught_up(srv->cluster.consensus, id);
}

#ifdef RR_TEST_HOOKS
void rr_server_test_cut_group(rr_server_t *srv, uint32_t group_id, bool cut)
{
	atomic_store(&srv->test_cut, cut ? group_id + 1u : 0u);
}

void rr_server_test_close_group(rr_server_t *srv, uint32_t group_id)
{
	atomic_store(&srv->test_close, group_id);
}

void rr_server_test_hold_group(rr_server_t *srv, uint32_t group_id)
{
	atomic_store(&srv->test_hold, group_id);
}

void rr_server_test_fail_group(rr_server_t *srv, uint32_t group_id)
{
	rr_server_test_fail_group_status(srv, group_id, RR_ERR_IO);
}

void rr_server_test_fail_group_status(rr_server_t *srv, uint32_t group_id, rr_status_t st)
{
	atomic_store(&srv->test_fail_st, (int) st);
	atomic_store(&srv->test_fail, group_id);
}

rr_status_t rr_server_test_log_full(rr_server_t *srv, uint32_t group_id, rr_status_t st)
{
	rr_server_group_t *g =
	    group_id == RR_GROUP_CLUSTER_ID ? &srv->cluster : rr_server_group_find(srv, group_id);

	if (g == NULL || g->flusher == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	rr_flusher_test_fail_append(g->flusher, st);
	return RR_OK;
}

void rr_server_test_applied_read_fail(rr_server_t *srv, rr_status_t st)
{
	atomic_store(&srv->test_applied_read, (int) st);
}

void rr_server_test_install_fail(rr_server_t *srv, rr_status_t st)
{
	srv->test_install_fail = st;
}

static rr_status_t fill_copy(void *ctx, uint8_t *out, size_t len)
{
	memcpy(out, *(const uint8_t *const *) ctx, len);
	return RR_OK;
}

rr_status_t rr_server_test_propose(rr_server_t *srv, uint32_t group_id, uint8_t kind,
                                   const uint8_t *payload, size_t len, uint64_t *index)
{
	rr_server_group_t *g = rr_server_group_find(srv, group_id);

	return g == NULL ? RR_ERR_NOT_FOUND
	                 : rr_srvfull_propose(g, kind, len, fill_copy, &payload, index);
}

bool rr_server_test_admin_ready(const rr_server_t *srv)
{
	return srv->cluster.consensus != NULL && rr_server_is_leader(srv, RR_GROUP_CLUSTER_ID) &&
	       rr_srvtopic_table_ready(srv);
}

rr_status_t rr_server_test_group(rr_server_t *srv, uint32_t group_id, rr_server_test_group_t *out)
{
	const rr_server_group_t *g = rr_server_group_find(srv, group_id);

	if (g == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	out->leader = rr_consensus_is_leader(g->consensus) != 0;
	out->term = rr_consensus_term(g->consensus);
	out->applied = rr_consensus_applied_index(g->consensus);
	out->commit = rr_consensus_commit_index(g->consensus);
	out->synced = rr_flusher_synced_index(g->flusher);
	out->checkpoint_index = g->replay.meta.applied_index;
	out->topics = rr_apply_topic_count(g->replay.apply);
	out->member_count = rr_consensus_members(g->consensus, out->members, RR_CONSENSUS_MEMBERS_MAX);

	const rr_meta_group_t *row = rr_apply_group_row(srv->cluster.replay.apply, group_id);

	out->row_changed = row != NULL ? row->changed_index : 0;
	memset(&out->row, 0, sizeof(out->row));

	if (row != NULL) {
		out->row = row->place;
	}

	out->join_floor = g->vote.join_floor;
	out->founded = rr_apply_founded_index(srv->cluster.replay.apply);
	out->cluster_members = *rr_apply_members(srv->cluster.replay.apply);
	out->cursor_max = 0;

	const rr_cursor_table_t *cursors = rr_apply_cursors(g->replay.apply);

	for (size_t i = 0; i < rr_cursor_table_count(cursors); i++) {
		uint64_t value = rr_cursor_table_row(cursors, i)->value;

		out->cursor_max = value > out->cursor_max ? value : out->cursor_max;
	}

	return RR_OK;
}

void rr_server_test_probe_answer(struct rr_server *srv)
{
	uint32_t req = atomic_exchange_explicit(&srv->test_probe_req, 0u, memory_order_acquire);

	if (req == 0) {
		return;
	}

	srv->test_probe_st = rr_server_test_group(srv, req - 1u, &srv->test_probe_out);
	atomic_fetch_add_explicit(&srv->test_probe_seq, 1u, memory_order_release);
}

rr_status_t rr_server_test_probe(rr_server_t *srv, uint32_t group_id, rr_server_test_group_t *out,
                                 uint32_t timeout_ms)
{
	uint64_t seq = atomic_load_explicit(&srv->test_probe_seq, memory_order_acquire);
	uint64_t now = 0;
	bool taken = false;

	if (group_id == UINT32_MAX || rr_clock_monotonic_us(&now) != RR_OK) {
		return RR_ERR_INVALID;
	}

	uint64_t end = now + (uint64_t) timeout_ms * 1000u;

	atomic_store_explicit(&srv->test_probe_req, group_id + 1u, memory_order_release);

	while (atomic_load_explicit(&srv->test_probe_seq, memory_order_acquire) == seq) {
		if (!taken && (rr_clock_monotonic_us(&now) != RR_OK || now >= end)) {
			/* A tick that took the request is writing its answer: wait for it. */
			if (atomic_exchange_explicit(&srv->test_probe_req, 0u, memory_order_acq_rel) != 0) {
				return RR_ERR_TIMEOUT;
			}

			taken = true;
		}

		rr_clock_sleep_ms(1);
	}

	*out = srv->test_probe_out;
	return srv->test_probe_st;
}
#endif

size_t rr_server_group_members(const rr_server_t *srv, uint32_t group_id,
                               rr_consensus_member_t *out, size_t max)
{
	const rr_server_group_t *g = rr_server_group_find_const(srv, group_id);

	return g != NULL ? rr_consensus_members(g->consensus, out, max) : 0;
}

void rr_srvmember_tick(struct rr_server *srv)
{
	if (!rr_consensus_is_leader(srv->cluster.consensus)) {
		srv->promoting_id = 0;
		return;
	}

	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	size_t total = rr_consensus_members(srv->cluster.consensus, members, RR_CONSENSUS_MEMBERS_MAX);
	bool pending = false;

	if (total > RR_CONSENSUS_MEMBERS_MAX) {
		total = RR_CONSENSUS_MEMBERS_MAX;
	}

	for (size_t i = 0; i < total; i++) {
		const rr_consensus_member_t *m = &members[i];

		if (m->voting || m->read_only) {
			continue;
		}

		if (m->id == srv->promoting_id) {
			pending = true;
			continue;
		}

		if (!rr_consensus_member_caught_up(srv->cluster.consensus, m->id)) {
			continue;
		}

		rr_status_t st = rr_consensus_member_promote(srv->cluster.consensus, m->id, 0);

		if (st == RR_OK) {
			RR_LOG_INFO("promoting node %d to voting: it has caught up", (int) m->id);
			srv->promoting_id = m->id;
			pending = true;
		} else if (st != RR_ERR_TIMEOUT) {
			/* Not retried while this node leads: one WARN, not one per tick. */
			RR_LOG_WARN("cannot promote node %d, status %d", (int) m->id, (int) st);
			srv->promoting_id = m->id;
			pending = true;
		}

		break;
	}

	if (!pending) {
		srv->promoting_id = 0;
	}
}
