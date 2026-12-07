/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/log.h"
#include "server_state_internal.h"

static const rr_group_place_t ALL_NODES = {.flags = RR_GROUP_FLAG_ALL_NODES};

static const rr_consensus_member_t *find(const rr_consensus_member_t *t, size_t n, int32_t id)
{
	for (size_t i = 0; i < n; i++) {
		if (t[i].id == id) {
			return &t[i];
		}
	}

	return NULL;
}

static void log_refused(const char *action, int32_t id, rr_status_t st)
{
	if (st != RR_OK && st != RR_ERR_TIMEOUT && st != RR_ERR_EXISTS) {
		RR_LOG_DEBUG("the data group cannot %s node %d yet, status %d", action, (int) id, (int) st);
	}
}

const rr_group_place_t *rr_srvmember_place(const struct rr_server *srv, uint32_t group_id,
                                           uint64_t *changed_index)
{
	const rr_meta_group_t *row = rr_apply_group_row(srv->cluster.replay.apply, group_id);

	*changed_index = row != NULL ? row->changed_index : 0;

	if (row != NULL) {
		return &row->place;
	}

	return group_id == RR_GROUP_DEFAULT_ID ? &ALL_NODES : NULL;
}

bool rr_srvmember_listed(const struct rr_server *srv, uint32_t group_id, uint32_t node_id)
{
	uint64_t changed = 0;
	const rr_group_place_t *place = rr_srvmember_place(srv, group_id, &changed);
	rr_group_members_t want;

	if (place == NULL) {
		return false;
	}

	rr_group_place_effective(place, rr_apply_members(srv->cluster.replay.apply), &want);
	return rr_group_members_find(&want, node_id) >= 0;
}

bool rr_srvmember_elsewhere(const struct rr_server *srv, uint32_t group_id)
{
	uint64_t changed = 0;

	for (const rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		if (g->id == group_id) {
			return false;
		}
	}

	return rr_srvmember_place(srv, group_id, &changed) != NULL &&
	       !rr_srvmember_listed(srv, group_id, srv->cfg.global.node_id);
}

/* Add a listed node that is not in the data group. True when it tried, or the node is skipped. */
static bool add_missing(rr_server_group_t *g, const rr_group_members_t *want,
                        const rr_consensus_member_t *cl, size_t ncl,
                        const rr_consensus_member_t *dt, size_t ndt, uint64_t follows)
{
	const rr_group_members_t *cluster = rr_apply_members(g->srv->cluster.replay.apply);

	for (uint8_t i = 0; i < want->count; i++) {
		int32_t id = (int32_t) want->ids[i];
		const rr_consensus_member_t *c = find(cl, ncl, id);

		if (find(dt, ndt, id) != NULL) {
			continue;
		}

		if (rr_group_members_find(cluster, want->ids[i]) < 0) {
			if (g->reconcile_warned != id) {
				RR_LOG_WARN("a listed node is not a cluster member: it is skipped (group = %u, "
				            "node = %d)",
				            (unsigned) g->id, (int) id);
				g->reconcile_warned = id;
			}

			continue;
		}

		if (c == NULL) {
			continue;
		}

		bool voter = ((want->voters >> i) & 1u) != 0;
		rr_status_t st =
		    rr_consensus_member_add(g->consensus, id, c->host, c->port, !voter, follows);

		log_refused("add", id, st);
		return true;
	}

	return false;
}

/*
 * One change per call: add a listed node as a learner, promote a listed voter, remove a node that
 * is not listed. A change that is in progress or not yet possible is tried again. The tables of
 * this node can be behind the ones that an earlier leader followed: it waits until they are not.
 */
void rr_srvmember_reconcile_tick(rr_server_group_t *g)
{
	struct rr_server *srv = g->srv;
	rr_consensus_member_t cl[RR_CONSENSUS_MEMBERS_MAX];
	rr_consensus_member_t dt[RR_CONSENSUS_MEMBERS_MAX];
	rr_consensus_t *data = g->consensus;
	uint64_t changed = 0;
	const rr_group_place_t *place = rr_srvmember_place(srv, g->id, &changed);
	uint64_t follows = srv->cluster.members_index;

	follows = changed > follows ? changed : follows;

	if (place == NULL || !rr_consensus_is_leader(data) ||
	    rr_consensus_applied_term(data) != rr_consensus_term(data) || follows < g->members_index) {
		return;
	}

	rr_group_members_t want;

	rr_group_place_effective(place, rr_apply_members(srv->cluster.replay.apply), &want);

	size_t ncl = rr_consensus_members(srv->cluster.consensus, cl, RR_CONSENSUS_MEMBERS_MAX);
	size_t ndt = rr_consensus_members(data, dt, RR_CONSENSUS_MEMBERS_MAX);

	ncl = ncl > RR_CONSENSUS_MEMBERS_MAX ? RR_CONSENSUS_MEMBERS_MAX : ncl;
	ndt = ndt > RR_CONSENSUS_MEMBERS_MAX ? RR_CONSENSUS_MEMBERS_MAX : ndt;

	if (add_missing(g, &want, cl, ncl, dt, ndt, follows)) {
		return;
	}

	for (size_t i = 0; i < ndt; i++) {
		if (!dt[i].voting && rr_group_members_votes(&want, (uint32_t) dt[i].id)) {
			log_refused("promote", dt[i].id, rr_consensus_member_promote(data, dt[i].id, follows));
			return;
		}
	}

	for (size_t i = 0; i < ndt; i++) {
		if (rr_group_members_find(&want, (uint32_t) dt[i].id) < 0) {
			log_refused("remove", dt[i].id, rr_consensus_member_remove(data, dt[i].id, follows));
			return;
		}
	}
}
