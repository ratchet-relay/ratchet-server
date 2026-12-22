/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "consensus_internal.h"
#include "raft_private.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/txlog_entry.h"

/* A log that is replayed can hold the removal of this node and its later return: not a removal. */
static bool later_readd(rr_consensus_t *c, uint64_t idx)
{
	uint64_t last = (uint64_t) raft_get_current_idx(c->raft);
	bool found = false;

	for (uint64_t i = idx + 1; i <= last && !found; i++) {
		raft_entry_t *e = rr_cons_get(c, i);
		rr_consensus_entry_t view;
		rr_config_change_t ch;

		if (e == NULL) {
			break;
		}

		found = rr_cons_entry_view(e, i, &view) && view.kind == RR_TXLOG_CONFIG &&
		        rr_config_payload_decode(view.payload, view.payload_len, &ch) == RR_OK &&
		        ch.node_id == c->self_id && ch.op != RR_CONFIG_REMOVE;
		raft_entry_release(e);
	}

	return found;
}

static int cb_applylog(raft_server_t *raft, void *udata, raft_entry_t *ety, raft_index_t idx)
{
	rr_consensus_t *c = udata;
	rr_consensus_entry_t view;

	RR_UNUSED(raft);

	if (!rr_cons_entry_view(ety, (uint64_t) idx, &view)) {
		return RAFT_ERR_SHUTDOWN;
	}

	if (view.kind == RR_TXLOG_CONFIG) {
		rr_config_change_t ch;

		if (rr_config_payload_decode(view.payload, view.payload_len, &ch) != RR_OK) {
			return RAFT_ERR_SHUTDOWN;
		}

		if (rr_cons_members_apply(c, &ch) != RR_OK &&
		    !(ch.op == RR_CONFIG_REMOVE && later_readd(c, (uint64_t) idx))) {
			RR_LOG_ERROR("this node was removed from the group");
			return RAFT_ERR_SHUTDOWN;
		}
	}

	bool may_keep = rr_cons_pins_room(&c->pins, c->pin_bytes, view.payload_len);

	/* trim_window releases once per tick: a tick that applies more than the budget asks here. */
	if (!may_keep && c->ops.written_index != NULL) {
		rr_cons_pins_release_upto(&c->pins, c->ops.written_index(c->ops.ctx));
		may_keep = rr_cons_pins_room(&c->pins, c->pin_bytes, view.payload_len);
	}

	bool kept = false;

	if (c->ops.apply(c->ops.ctx, &view, may_keep, &kept) != RR_OK) {
		return RAFT_ERR_SHUTDOWN;
	}

	if (kept && c->ops.written_index != NULL &&
	    rr_cons_pin_push(&c->pins, ety, (uint64_t) idx) != RR_OK) {
		RR_LOG_ERROR("out of memory: an applied entry cannot be kept for the store");
		return RAFT_ERR_SHUTDOWN;
	}

	return 0;
}

/* An entry whose view fails is ready: the apply reports it as before. */
static int cb_apply_ready(raft_server_t *raft, void *udata, raft_entry_t *ety, raft_index_t idx)
{
	rr_consensus_t *c = udata;
	rr_consensus_entry_t view;

	RR_UNUSED(raft);

	if (!rr_cons_entry_view(ety, (uint64_t) idx, &view)) {
		return 1;
	}

	return c->ops.apply_ready(c->ops.ctx, &view) ? 1 : 0;
}

static int cb_persist_metadata(raft_server_t *raft, void *udata, raft_term_t term,
                               raft_node_id_t vote)
{
	rr_consensus_t *c = udata;

	RR_UNUSED(raft);

	return c->ops.persist(c->ops.ctx, (uint64_t) term, (int32_t) vote) == RR_OK ? 0
	                                                                            : RAFT_ERR_SHUTDOWN;
}

static raft_node_id_t cb_get_node_id(raft_server_t *raft, void *udata, raft_entry_t *ety,
                                     raft_index_t idx)
{
	rr_config_change_t ch;

	RR_UNUSED(raft);
	RR_UNUSED(udata);
	RR_UNUSED(idx);

	if (rr_config_payload_decode((const uint8_t *) ety->data, ety->data_len, &ch) != RR_OK) {
		return RAFT_NODE_ID_NONE;
	}

	return (raft_node_id_t) ch.node_id;
}

/* A node came or went. Initial nodes have no entry: the creation code already knows them. */
static void cb_membership(raft_server_t *raft, void *udata, raft_node_t *node, raft_entry_t *ety,
                          raft_membership_e type)
{
	rr_consensus_t *c = udata;
	rr_consensus_member_t m;
	rr_config_change_t ch;

	if (node == NULL || (int32_t) raft_node_get_id(node) == (int32_t) raft_get_nodeid(raft)) {
		return;
	}

	memset(&m, 0, sizeof(m));
	m.id = (int32_t) raft_node_get_id(node);

	if (type == RAFT_MEMBERSHIP_ADD) {
		if (ety == NULL ||
		    rr_config_payload_decode((const uint8_t *) ety->data, ety->data_len, &ch) != RR_OK) {
			return;
		}

		m.voting = (uint8_t) (ch.op != RR_CONFIG_ADD_NONVOTING);
		m.read_only = ch.read_only ? 1u : 0u;
		m.port = ch.port;
		memcpy(m.host, ch.host,
		       sizeof(ch.host) < sizeof(m.host) ? sizeof(ch.host) : sizeof(m.host));

		if (rr_cons_peer_add(c, m.id) != RR_OK) {
			c->failed = true;
			return;
		}

		rr_cons_member_event(c, 1, &m);
		return;
	}

	rr_cons_peer_remove(c, m.id);
	rr_cons_member_event(c, 0, &m);
}

/* The leader's node_has_sufficient_logs: tell the operator that a promotion is possible. */
static int cb_has_sufficient_logs(raft_server_t *raft, void *udata, raft_node_t *node)
{
	RR_UNUSED(raft);
	RR_UNUSED(udata);
	RR_LOG_INFO("node %d has caught up and can be promoted", (int) raft_node_get_id(node));

	return 0;
}

static raft_time_t cb_timestamp(raft_server_t *raft, void *udata)
{
	rr_consensus_t *c = udata;

	RR_UNUSED(raft);

	return (raft_time_t) c->ops.monotonic_us(c->ops.ctx);
}

static int send_msg(rr_consensus_t *c, raft_node_t *node, const rr_consensus_msg_t *msg)
{
	int32_t to = (int32_t) raft_node_get_id(node);

	return c->ops.send(c->ops.ctx, to, msg) == RR_OK ? 0 : RAFT_ERR_SHUTDOWN;
}

static int cb_send_requestvote(raft_server_t *raft, void *udata, raft_node_t *node,
                               raft_requestvote_req_t *req)
{
	rr_consensus_msg_t msg;

	RR_UNUSED(raft);
	memset(&msg, 0, sizeof(msg));
	msg.type = RR_CONSENSUS_VOTE_REQ;
	msg.term = (uint64_t) req->term;
	msg.prevote = (uint8_t) req->prevote;
	msg.candidate_id = (int32_t) req->candidate_id;
	msg.last_log_idx = (uint64_t) req->last_log_idx;
	msg.last_log_term = (uint64_t) req->last_log_term;

	return send_msg(udata, node, &msg);
}

static rr_status_t entries_reserve(rr_consensus_t *c, size_t n)
{
	if (n <= c->msg_entries_cap) {
		return RR_OK;
	}

	size_t cap = c->msg_entries_cap == 0 ? 64 : c->msg_entries_cap;

	while (cap < n) {
		cap *= 2;
	}

	rr_consensus_entry_t *p = rr_realloc(RR_MEM_CONSENSUS, c->msg_entries, cap * sizeof(*p));

	if (p == NULL) {
		return RR_ERR_NOMEM;
	}

	c->msg_entries = p;
	c->msg_entries_cap = cap;

	return RR_OK;
}

static int cb_send_appendentries(raft_server_t *raft, void *udata, raft_node_t *node,
                                 raft_appendentries_req_t *req)
{
	rr_consensus_t *c = udata;
	rr_consensus_msg_t msg;
	size_t n = (size_t) req->n_entries;

	RR_UNUSED(raft);

	if (entries_reserve(c, n) != RR_OK) {
		return RAFT_ERR_NOMEM;
	}

	for (size_t i = 0; i < n; i++) {
		if (!rr_cons_entry_view(req->entries[i], (uint64_t) req->prev_log_idx + 1 + i,
		                        &c->msg_entries[i])) {
			return RAFT_ERR_SHUTDOWN;
		}
	}

	memset(&msg, 0, sizeof(msg));
	msg.type = RR_CONSENSUS_APPEND_REQ;
	msg.term = (uint64_t) req->term;
	msg.leader_id = (int32_t) req->leader_id;
	msg.msg_id = (uint64_t) req->msg_id;
	msg.prev_log_idx = (uint64_t) req->prev_log_idx;
	msg.prev_log_term = (uint64_t) req->prev_log_term;
	msg.leader_commit = (uint64_t) req->leader_commit;
	msg.entries = c->msg_entries;
	msg.entry_count = (uint32_t) n;

	if (n > 0) {
		rr_cons_inflight_push(c, (int32_t) raft_node_get_id(node), msg.msg_id,
		                      c->ops.monotonic_us(c->ops.ctx));
	}

	return send_msg(c, node, &msg);
}

/* Heartbeats always pass: they clear a ring that a dropped message left full. */
static int cb_backpressure(raft_server_t *raft, void *udata, raft_node_t *node)
{
	rr_consensus_t *c = udata;

	if (raft_node_get_next_idx(node) > raft_get_current_idx(raft)) {
		return 0;
	}

	int32_t id = (int32_t) raft_node_get_id(node);

	if (rr_cons_inflight_count(c, id) >= c->inflight_cap &&
	    !rr_cons_inflight_expire(c, id, c->ops.monotonic_us(c->ops.ctx))) {
		return 1;
	}

	/* A follower that is behind gets one read per tick, so new entries to the others go first. */
	if ((uint64_t) raft_node_get_next_idx(node) <= c->win.base && rr_cons_log_read_used(c, id)) {
		c->send_deferred = true;

		return 1;
	}

	return 0;
}

/* Fill the message with whole entries up to the byte cap, and at least one entry. */
static raft_index_t cb_get_entries_to_send(raft_server_t *raft, void *udata, raft_node_t *node,
                                           raft_index_t idx, raft_index_t entries_n,
                                           raft_entry_t **entries)
{
	rr_consensus_t *c = udata;

	if (idx <= 0 || entries_n <= 0) {
		return 0;
	}

	if ((uint64_t) idx > c->win.base) {
		return (raft_index_t) rr_cons_get_many(c, (uint64_t) idx, (size_t) entries_n,
		                                       c->append_bytes, entries);
	}

	int32_t id = (int32_t) raft_node_get_id(node);
	size_t n = rr_cons_get_many(c, (uint64_t) idx, (size_t) entries_n, c->append_bytes, entries);

	rr_cons_log_read_mark(c, id);

	/* Only entries at or below the window base: they are applied, so their terms never change. */
	if (n > 0 && (uint64_t) idx + n - 1 <= c->win.base) {
		rr_cons_sent_note(c, id, (uint64_t) idx + n - 1, (uint64_t) entries[n - 1]->term,
		                  (uint64_t) raft_get_current_term(raft));
	}

	return (raft_index_t) n;
}

/* The term of the last entry read for this follower: the next message starts right after it. */
static int cb_get_previous_term(raft_server_t *raft, void *udata, raft_node_t *node,
                                raft_index_t idx, raft_term_t *term)
{
	rr_consensus_t *c = udata;
	uint64_t t = 0;

	if (idx <= 0 || !rr_cons_sent_term(c, (int32_t) raft_node_get_id(node), (uint64_t) idx,
	                                   (uint64_t) raft_get_current_term(raft), &t)) {
		return 0;
	}

	*term = (raft_term_t) t;

	return 1;
}

void rr_cons_callbacks(raft_cbs_t *out, bool with_send, bool with_ready)
{
	memset(out, 0, sizeof(*out));
	out->applylog = cb_applylog;
	out->persist_metadata = cb_persist_metadata;
	out->get_node_id = cb_get_node_id;
	out->timestamp = cb_timestamp;
	out->notify_membership_event = cb_membership;
	out->node_has_sufficient_logs = cb_has_sufficient_logs;

	if (with_ready) {
		out->apply_ready = cb_apply_ready;
	}

	if (with_send) {
		out->send_requestvote = cb_send_requestvote;
		out->send_appendentries = cb_send_appendentries;
		out->get_entries_to_send = cb_get_entries_to_send;
		out->get_previous_term = cb_get_previous_term;
		out->backpressure = cb_backpressure;
		out->get_snapshot_chunk = rr_cons_get_snapshot_chunk;
		out->send_snapshot = rr_cons_send_snapshot;
		out->store_snapshot_chunk = rr_cons_store_snapshot_chunk;
		out->clear_snapshot = rr_cons_clear_snapshot;
		out->load_snapshot = rr_cons_load_snapshot;
		out->send_timeoutnow = rr_cons_send_timeoutnow;
		out->notify_transfer_event = rr_cons_transfer_event;
	}
}
