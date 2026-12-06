/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "consensus_internal.h"
#include "raft_private.h"
#include "ratchet/consensus/consensus.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"

rr_status_t rr_consensus_transfer_leader(rr_consensus_t *c, int32_t id)
{
	if (c->failed) {
		return RR_ERR_IO;
	}

	if (!raft_is_leader(c->raft)) {
		return RR_ERR_DENIED;
	}

	if (id == c->self_id) {
		return RR_ERR_EXISTS;
	}

	raft_node_t *n = id < 0 ? NULL : raft_get_node(c->raft, (raft_node_id_t) id);

	if (n == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	/* The library would wait for a learner, and refuse every proposal until it gives up. */
	if (!raft_node_is_voting(n)) {
		return RR_ERR_INVALID;
	}

	int e = raft_transfer_leader(c->raft, (raft_node_id_t) id, 0);

	if (e != 0) {
		return rr_cons_map_error(e);
	}

	RR_LOG_INFO("leader transfer to node %d started", (int) id);
	return RR_OK;
}

int32_t rr_consensus_transfer_target(const rr_consensus_t *c)
{
	raft_node_id_t id = raft_get_transfer_leader(c->raft);

	return id == RAFT_NODE_ID_NONE ? -1 : (int32_t) id;
}

uint64_t rr_consensus_member_match(const rr_consensus_t *c, int32_t id)
{
	raft_node_t *n = id < 0 ? NULL : raft_get_node(c->raft, (raft_node_id_t) id);

	if (n == NULL || !raft_is_leader(c->raft) || id == c->self_id) {
		return 0;
	}

	return (uint64_t) raft_node_get_match_idx(n);
}

int rr_cons_send_timeoutnow(raft_server_t *raft, void *udata, raft_node_t *node)
{
	rr_consensus_t *c = udata;
	rr_consensus_msg_t msg;

	memset(&msg, 0, sizeof(msg));
	msg.type = RR_CONSENSUS_TIMEOUT_NOW;
	msg.term = (uint64_t) raft_get_current_term(raft);
	msg.leader_id = c->self_id;

	return c->ops.send(c->ops.ctx, (int32_t) raft_node_get_id(node), &msg) == RR_OK
	           ? 0
			   : RAFT_ERR_SHUTDOWN;
}

void rr_cons_transfer_event(raft_server_t *raft, void *udata, raft_leader_transfer_e result)
{
	RR_UNUSED(udata);

	if (result == RAFT_LEADER_TRANSFER_TIMEOUT) {
		RR_LOG_WARN("leader transfer timed out: this node still leads (term %llu)",
		            (unsigned long long) raft_get_current_term(raft));
	} else {
		RR_LOG_INFO("leader transfer ended: node %d leads (term %llu)",
		            (int) raft_get_leader_id(raft),
		            (unsigned long long) raft_get_current_term(raft));
	}
}

rr_status_t rr_cons_recv_timeout_now(rr_consensus_t *c, int32_t from, const rr_consensus_msg_t *m)
{
	if (m->leader_id != from || (raft_term_t) m->term != raft_get_current_term(c->raft) ||
	    raft_get_leader_id(c->raft) != (raft_node_id_t) from) {
		RR_LOG_DEBUG("TimeoutNow from node %d dropped: not the leader of term %llu", (int) from,
		             (unsigned long long) m->term);
		return RR_OK;
	}

	return raft_timeout_now(c->raft) == 0 ? RR_OK : RR_ERR_IO;
}
