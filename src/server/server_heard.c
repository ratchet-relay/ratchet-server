/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>

#include "ratchet/core/log.h"
#include "server_clock_internal.h"
#include "server_state_internal.h"

void rr_srvheard_note(struct rr_server *srv, int32_t from)
{
	uint64_t now = 0;

	if (rr_srvclock_us(&now) != RR_OK) {
		return;
	}

	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		if (from == rr_consensus_leader_id(g->consensus)) {
			g->leader_heard_us = now;
		}
	}

	for (size_t i = 0; i < srv->heard_count; i++) {
		if (srv->heard[i].id == from) {
			srv->heard[i].us = now;
			return;
		}
	}

	size_t slot = srv->heard_count;

	if (slot < RR_CONSENSUS_MEMBERS_MAX) {
		srv->heard_count++;
	} else {
		/* The live peers are fewer than the entries: the oldest entry left or is down. */
		slot = 0;

		for (size_t i = 1; i < RR_CONSENSUS_MEMBERS_MAX; i++) {
			if (now - srv->heard[i].us > now - srv->heard[slot].us) {
				slot = i;
			}
		}
	}

	srv->heard[slot].id = from;
	srv->heard[slot].us = now;
}

/* True when this node and the voters heard within the window are a majority of the voters. */
static bool majority_heard(const rr_server_group_t *g, uint64_t now, uint64_t window_us)
{
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	size_t count = rr_consensus_members(g->consensus, members, RR_CONSENSUS_MEMBERS_MAX);
	size_t voters = 0;
	size_t alive = 0;

	for (size_t i = 0; i < count && i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		if (!members[i].voting) {
			continue;
		}

		voters++;

		if (members[i].id == (int32_t) g->srv->cfg.global.node_id) {
			alive++;
			continue;
		}

		for (size_t j = 0; j < g->srv->heard_count; j++) {
			if (g->srv->heard[j].id == members[i].id && now - g->srv->heard[j].us <= window_us) {
				alive++;
				break;
			}
		}
	}

	return voters == 0 || alive * 2u > voters;
}

/* True for a non-voting node that knows no leader: it was not added to a group yet. */
static bool waiting_to_join(const rr_server_group_t *g)
{
	if (rr_consensus_leader_id(g->consensus) >= 0) {
		return false;
	}

	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	size_t count = rr_consensus_members(g->consensus, members, RR_CONSENSUS_MEMBERS_MAX);

	for (size_t i = 0; i < count && i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		if (members[i].id == (int32_t) g->srv->cfg.global.node_id) {
			return !members[i].voting;
		}
	}

	return false;
}

void rr_srvlease_fence_check(rr_server_group_t *g)
{
	uint64_t now = 0;

	if (rr_srvclock_us(&now) != RR_OK) {
		return;
	}

	uint64_t window_us = g->srv->cfg.global.owner_timeout_ms * 1000ull;
	bool fenced = false;

	if (rr_consensus_is_leader(g->consensus)) {
		g->leader_heard_us = now;
		fenced = !majority_heard(g, now, window_us);
	} else {
		if (g->leader_heard_us == 0) {
			g->leader_heard_us = now;
		}

		fenced = now - g->leader_heard_us > window_us;
	}

	if (fenced == g->lease_fenced) {
		return;
	}

	g->lease_fenced = fenced;
	g->sub_reconcile = true;

	if (fenced && g->srv->forming) {
		RR_LOG_WARN("forming: run rr_cluster start-cluster to found the cluster "
		            "(owner_timeout = %llu ms)",
		            (unsigned long long) g->srv->cfg.global.owner_timeout_ms);
	} else if (fenced && waiting_to_join(g)) {
		RR_LOG_WARN("waiting to be added: run rr_cluster add-node --node=HOST:PORT on the leader "
		            "(owner_timeout = %llu ms)",
		            (unsigned long long) g->srv->cfg.global.owner_timeout_ms);
	} else if (fenced) {
		RR_LOG_WARN("no contact with group %s, consumers stop (term %llu, leader %d, "
		            "owner_timeout = %llu ms)",
		            rr_server_group_name(g->srv, g->id),
		            (unsigned long long) rr_consensus_term(g->consensus),
		            (int) rr_consensus_leader_id(g->consensus),
		            (unsigned long long) g->srv->cfg.global.owner_timeout_ms);
	} else {
		g->lease_flush_us = 0;
		RR_LOG_INFO("contact with group %s is back, consumers may start again (term %llu)",
		            rr_server_group_name(g->srv, g->id),
		            (unsigned long long) rr_consensus_term(g->consensus));
	}
}
