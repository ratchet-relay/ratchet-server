/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>

#include "ratchet/core/log.h"
#include "server_admit_internal.h"

static bool cluster_member(const struct rr_server *srv, int32_t id)
{
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	size_t n = rr_consensus_members(srv->cluster.consensus, members, RR_CONSENSUS_MEMBERS_MAX);

	for (size_t i = 0; i < n && i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		if (members[i].id == id) {
			return true;
		}
	}

	return false;
}

rr_status_t rr_srvadmit_sender(rr_server_group_t *g, int32_t from, const rr_consensus_msg_t *msg)
{
	/* A vote stays refused: a node that this copy does not know must not change who leads it. */
	bool leads = msg->type == RR_CONSENSUS_APPEND_REQ || msg->type == RR_CONSENSUS_SNAPSHOT_REQ;

	if (!leads || rr_consensus_member_known(g->consensus, from)) {
		return RR_OK;
	}

	if (msg->term < rr_consensus_term(g->consensus) || !cluster_member(g->srv, from)) {
		return RR_OK;
	}

	rr_status_t st = rr_consensus_member_admit(g->consensus, from);

	if (st == RR_OK) {
		RR_LOG_INFO("node %d leads group %u but is not in its copy here: it is added without a "
		            "vote until the log catches up",
		            (int) from, (unsigned) g->id);
	} else {
		RR_LOG_WARN("cannot add node %d, which leads group %u, to its copy here, status %d",
		            (int) from, (unsigned) g->id, (int) st);
	}

	return st;
}
