/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "consensus_internal.h"
#include "raft_private.h"
#include "ratchet/consensus/consensus.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"

static rr_status_t send_to(rr_consensus_t *c, int32_t to, const rr_consensus_msg_t *msg)
{
	return c->ops.send(c->ops.ctx, to, msg);
}

static rr_status_t recv_vote_req(rr_consensus_t *c, raft_node_t *node, int32_t from,
                                 const rr_consensus_msg_t *m)
{
	raft_requestvote_req_t req = {.prevote = m->prevote,
	                              .term = (raft_term_t) m->term,
	                              .candidate_id = (raft_node_id_t) m->candidate_id,
	                              .last_log_idx = (raft_index_t) m->last_log_idx,
	                              .last_log_term = (raft_term_t) m->last_log_term};
	raft_requestvote_resp_t resp = {0};

	if (raft_recv_requestvote(c->raft, node, &req, &resp) != 0) {
		return RR_ERR_IO;
	}

	rr_consensus_msg_t out;

	memset(&out, 0, sizeof(out));
	out.type = RR_CONSENSUS_VOTE_RESP;
	out.term = (uint64_t) resp.term;
	out.prevote = (uint8_t) resp.prevote;
	out.request_term = (uint64_t) resp.request_term;
	out.vote_granted = (uint8_t) (resp.vote_granted != 0);

	return send_to(c, from, &out);
}

static rr_status_t recv_vote_resp(rr_consensus_t *c, raft_node_t *node, const rr_consensus_msg_t *m)
{
	raft_requestvote_resp_t resp = {.prevote = m->prevote,
	                                .request_term = (raft_term_t) m->request_term,
	                                .term = (raft_term_t) m->term,
	                                .vote_granted = m->vote_granted};

	return raft_recv_requestvote_response(c->raft, node, &resp) == 0 ? RR_OK : RR_ERR_IO;
}

static rr_status_t reserve_raft_entries(rr_consensus_t *c, size_t n)
{
	if (n <= c->msg_raft_entries_cap) {
		return RR_OK;
	}

	size_t cap = c->msg_raft_entries_cap == 0 ? 64 : c->msg_raft_entries_cap;

	while (cap < n) {
		cap *= 2;
	}

	raft_entry_t **p = rr_realloc(RR_MEM_CONSENSUS, c->msg_raft_entries, cap * sizeof(*p));

	if (p == NULL) {
		return RR_ERR_NOMEM;
	}

	c->msg_raft_entries = p;
	c->msg_raft_entries_cap = cap;

	return RR_OK;
}

static rr_status_t build_entries(rr_consensus_t *c, const rr_consensus_msg_t *m, size_t *built)
{
	*built = 0;

	rr_status_t st = reserve_raft_entries(c, m->entry_count);

	for (size_t i = 0; st == RR_OK && i < m->entry_count; i++) {
		const rr_consensus_entry_t *e = &m->entries[i];
		int type = rr_cons_type_for_entry(e->kind, e->payload, e->payload_len);
		raft_entry_t *r = type < 0 ? NULL : raft_entry_new(e->payload_len);

		if (type < 0) {
			st = RR_ERR_INVALID;
		} else if (r == NULL) {
			st = RR_ERR_NOMEM;
		} else {
			r->type = type;
			r->term = (raft_term_t) e->term;

			if (e->payload_len > 0) {
				memcpy(r->data, e->payload, e->payload_len);
			}

			c->msg_raft_entries[(*built)++] = r;
		}
	}

	return st;
}

static rr_status_t recv_append_req(rr_consensus_t *c, raft_node_t *node, int32_t from,
                                   const rr_consensus_msg_t *m)
{
	size_t built = 0;
	rr_status_t st = build_entries(c, m, &built);

	if (st == RR_OK) {
		raft_appendentries_req_t req = {.leader_id = (raft_node_id_t) m->leader_id,
		                                .msg_id = (raft_msg_id_t) m->msg_id,
		                                .term = (raft_term_t) m->term,
		                                .prev_log_idx = (raft_index_t) m->prev_log_idx,
		                                .prev_log_term = (raft_term_t) m->prev_log_term,
		                                .leader_commit = (raft_index_t) m->leader_commit,
		                                .n_entries = (raft_index_t) built,
		                                .entries = c->msg_raft_entries};
		raft_appendentries_resp_t resp = {0};

		c->in_append = true;

		int e = raft_recv_appendentries(c->raft, node, &req, &resp);

		c->in_append = false;
		st = e == 0 ? RR_OK : e == RAFT_ERR_COMMIT_CONFLICT ? RR_ERR_CORRUPT : RR_ERR_IO;
		c->failed = c->failed || st == RR_ERR_CORRUPT;

		if (st == RR_OK) {
			rr_consensus_msg_t out;

			memset(&out, 0, sizeof(out));
			out.type = RR_CONSENSUS_APPEND_RESP;
			out.term = (uint64_t) resp.term;
			out.msg_id = (uint64_t) resp.msg_id;
			out.success = (uint8_t) (resp.success != 0);
			out.current_idx = (uint64_t) resp.current_idx;
			st = rr_cons_reply(c, from, &out, resp.success ? (uint64_t) resp.current_idx : 0);
		}
	}

	for (size_t i = 0; i < built; i++) {
		raft_entry_release(c->msg_raft_entries[i]);
	}

	return st;
}

static rr_status_t recv_append_resp(rr_consensus_t *c, raft_node_t *node,
                                    const rr_consensus_msg_t *m)
{
	raft_appendentries_resp_t resp = {.msg_id = (raft_msg_id_t) m->msg_id,
	                                  .term = (raft_term_t) m->term,
	                                  .success = m->success,
	                                  .current_idx = (raft_index_t) m->current_idx};

	rr_cons_inflight_ack(c, (int32_t) raft_node_get_id(node), m->msg_id,
	                     c->ops.monotonic_us(c->ops.ctx));

	uint64_t held = (uint64_t) raft_node_get_match_idx(node);
	int e = raft_recv_appendentries_response(c->raft, node, &resp);
	uint64_t holds = (uint64_t) raft_node_get_match_idx(node);

	if (holds < held) {
		RR_LOG_ERROR("node %d lost log entries that it had acknowledged: it holds up to index "
		             "%llu, not %llu, and the leader sends them again",
		             (int) raft_node_get_id(node), (unsigned long long) holds,
		             (unsigned long long) held);
	}

	return e == 0 ? RR_OK : RR_ERR_IO;
}

void rr_consensus_leader_alive(rr_consensus_t *c, int32_t peer)
{
	int reset = raft_leader_alive(c->raft, (raft_node_id_t) peer);

	RR_UNUSED(reset);
}

rr_status_t rr_consensus_recv(rr_consensus_t *c, int32_t from, const rr_consensus_msg_t *msg)
{
	if (c->failed) {
		return RR_ERR_IO;
	}

	raft_node_t *node = raft_get_node(c->raft, (raft_node_id_t) from);

	if (node == NULL || c->ops.send == NULL) {
		return RR_ERR_INVALID;
	}

	rr_status_t st;

	switch (msg->type) {
		case RR_CONSENSUS_VOTE_REQ:
			st = recv_vote_req(c, node, from, msg);
			break;
		case RR_CONSENSUS_VOTE_RESP:
			st = recv_vote_resp(c, node, msg);
			break;
		case RR_CONSENSUS_APPEND_REQ:
			st = recv_append_req(c, node, from, msg);
			break;
		case RR_CONSENSUS_APPEND_RESP:
			st = recv_append_resp(c, node, msg);
			break;
		case RR_CONSENSUS_SNAPSHOT_REQ:
			st = rr_cons_recv_snapshot_req(c, from, msg);
			break;
		case RR_CONSENSUS_SNAPSHOT_RESP:
			st = rr_cons_recv_snapshot_resp(c, node, msg);
			break;
		case RR_CONSENSUS_TIMEOUT_NOW:
			st = rr_cons_recv_timeout_now(c, from, msg);
			break;
		default:
			return RR_ERR_INVALID;
	}

	if (st == RR_ERR_IO) {
		c->failed = true;
	}

	return st;
}
