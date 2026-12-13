/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/log.h"
#include "server_clock_internal.h"
#include "server_state_internal.h"

#define FRESH_WARN_US (30ull * 1000000ull)

/* True when this node logged that node id less than FRESH_WARN_US ago; else it notes the time. */
static bool warned_recently(struct rr_server *srv, int32_t id, uint64_t now)
{
	size_t free_slot = RR_CONSENSUS_MEMBERS_MAX;

	for (size_t i = 0; i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		if (srv->fresh_warn[i].id == id) {
			bool recent = now - srv->fresh_warn[i].us < FRESH_WARN_US;

			if (!recent) {
				srv->fresh_warn[i].us = now;
			}

			return recent;
		}

		if (srv->fresh_warn[i].id == 0 && free_slot == RR_CONSENSUS_MEMBERS_MAX) {
			free_slot = i;
		}
	}

	if (free_slot < RR_CONSENSUS_MEMBERS_MAX) {
		srv->fresh_warn[free_slot].id = id;
		srv->fresh_warn[free_slot].us = now;
	}

	return false;
}

void rr_srvfresh_tick(struct rr_server *srv)
{
	if (srv->net == NULL) {
		return;
	}

	/* A founder that saved its committed list has state; it only waits for its restart. */
	bool fresh = srv->joiner_mode && srv->found_exit_us == 0 &&
	             rr_consensus_applied_index(srv->cluster.consensus) == 0;

	if (fresh != srv->fresh_sent) {
		srv->fresh_sent = fresh;
		rr_net_peers_set_fresh(srv->net, fresh);
	}

	int32_t ids[RR_CONSENSUS_MEMBERS_MAX];
	size_t count = rr_net_peers_take_fresh(srv->net, ids, RR_CONSENSUS_MEMBERS_MAX);

	if (count == 0) {
		return;
	}

	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	size_t total = rr_consensus_members(srv->cluster.consensus, members, RR_CONSENSUS_MEMBERS_MAX);
	uint64_t now = 0;

	if (rr_srvclock_us(&now) != RR_OK) {
		return;
	}

	for (size_t i = 0; i < count; i++) {
		for (size_t j = 0; j < total && j < RR_CONSENSUS_MEMBERS_MAX; j++) {
			if (members[j].id != ids[i] || !members[j].voting) {
				continue;
			}

			if (!warned_recently(srv, ids[i], now)) {
				RR_LOG_ERROR(
				    "node %s:%u has no state but is a voting member, so its link is "
				    "refused: run rr_cluster drop-node for it, then add it again (node id = %d)",
				    members[j].host, (unsigned) members[j].port, (int) ids[i]);
			}

			rr_net_peers_close_link(srv->net, ids[i]);
		}
	}
}
