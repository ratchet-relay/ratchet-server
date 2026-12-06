/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <stdint.h>

#include "ratchet/consensus/consensus.h"
#include "ratchet/core/log.h"
#include "server_state_internal.h"

void rr_srvleader_watch(rr_server_group_t *g)
{
	int32_t leader = rr_consensus_leader_id(g->consensus);
	uint64_t term = rr_consensus_term(g->consensus);

	if (leader < 0) {
		leader = 0;
	}

	if (leader == g->leader_seen && term == g->term_seen) {
		return;
	}

	const char *name = rr_server_group_name(g->srv, g->id);
	bool self = leader == (int32_t) g->srv->cfg.global.node_id;

	if (leader != 0 && leader != g->leader_seen) {
		RR_LOG_INFO("group %s is led by node %d%s (term %llu, group id = %u)", name, (int) leader,
		            self ? ", this node" : "", (unsigned long long) term, (unsigned) g->id);
	} else if (leader == 0 && g->leader_seen != 0) {
		RR_LOG_INFO("group %s lost its leader, node %d (term %llu, group id = %u)", name,
		            (int) g->leader_seen, (unsigned long long) term, (unsigned) g->id);
	} else if (leader == 0) {
		RR_LOG_DEBUG("group %s has no leader at term %llu (group id = %u)", name,
		             (unsigned long long) term, (unsigned) g->id);
	}

	g->leader_seen = leader;
	g->term_seen = term;
}
