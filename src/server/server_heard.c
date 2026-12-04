#include <stdbool.h>

#include "ratchet/core/log.h"
#include "ratchet/platform/clock.h"
#include "server_state_internal.h"

void rr_srvheard_note(struct rr_server *srv, int32_t from)
{
	uint64_t now = 0;

	if (rr_clock_monotonic_us(&now) != RR_OK) {
		return;
	}

	if (from == rr_consensus_leader_id(srv->data.consensus)) {
		srv->leader_heard_us = now;
	}

	for (size_t i = 0; i < srv->heard_count; i++) {
		if (srv->heard[i].id == from) {
			srv->heard[i].us = now;
			return;
		}
	}

	if (srv->heard_count < RR_CONSENSUS_MEMBERS_MAX) {
		srv->heard[srv->heard_count].id = from;
		srv->heard[srv->heard_count].us = now;
		srv->heard_count++;
	}
}

/* True when this node and the voters heard within the window are a majority of the voters. */
static bool majority_heard(const struct rr_server *srv, uint64_t now, uint64_t window_us)
{
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	size_t count = rr_consensus_members(srv->data.consensus, members, RR_CONSENSUS_MEMBERS_MAX);
	size_t voters = 0;
	size_t alive = 0;

	for (size_t i = 0; i < count && i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		if (!members[i].voting) {
			continue;
		}

		voters++;

		if (members[i].id == (int32_t) srv->cfg.global.node_id) {
			alive++;
			continue;
		}

		for (size_t j = 0; j < srv->heard_count; j++) {
			if (srv->heard[j].id == members[i].id && now - srv->heard[j].us <= window_us) {
				alive++;
				break;
			}
		}
	}

	return voters == 0 || alive * 2u > voters;
}

/* True for a non-voting node that knows no leader: it was not added to a group yet. */
static bool waiting_to_join(const struct rr_server *srv)
{
	if (rr_consensus_leader_id(srv->data.consensus) >= 0) {
		return false;
	}

	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	size_t count = rr_consensus_members(srv->data.consensus, members, RR_CONSENSUS_MEMBERS_MAX);

	for (size_t i = 0; i < count && i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		if (members[i].id == (int32_t) srv->cfg.global.node_id) {
			return !members[i].voting;
		}
	}

	return false;
}

void rr_srvlease_fence_check(struct rr_server *srv)
{
	uint64_t now = 0;

	if (rr_clock_monotonic_us(&now) != RR_OK) {
		return;
	}

	uint64_t window_us = srv->cfg.global.owner_timeout_ms * 1000ull;
	bool fenced = false;

	if (rr_consensus_is_leader(srv->data.consensus)) {
		srv->leader_heard_us = now;
		fenced = !majority_heard(srv, now, window_us);
	} else {
		if (srv->leader_heard_us == 0) {
			srv->leader_heard_us = now;
		}

		fenced = now - srv->leader_heard_us > window_us;
	}

	if (fenced == srv->lease_fenced) {
		return;
	}

	srv->lease_fenced = fenced;
	srv->sub_reconcile = true;

	if (fenced && srv->forming) {
		RR_LOG_WARN("forming: run rr_cluster start-cluster to found the cluster "
		            "(owner_timeout = %llu ms)",
		            (unsigned long long) srv->cfg.global.owner_timeout_ms);
	} else if (fenced && waiting_to_join(srv)) {
		RR_LOG_WARN("waiting to be added: run rr_cluster add-node --node=HOST:PORT on the leader "
		            "(owner_timeout = %llu ms)",
		            (unsigned long long) srv->cfg.global.owner_timeout_ms);
	} else if (fenced) {
		RR_LOG_WARN("no contact with the group, consumers stop (owner_timeout = %llu ms)",
		            (unsigned long long) srv->cfg.global.owner_timeout_ms);
	} else {
		srv->lease_flush_us = 0;
		RR_LOG_INFO("contact with the group is back, consumers may start again");
	}
}
