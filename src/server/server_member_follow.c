#include "ratchet/core/log.h"
#include "server_state_internal.h"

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

/*
 * One change per call. A change that is in progress or not yet possible is tried again. The member
 * list of this node can be behind the one that an earlier leader followed: it waits until it is
 * not.
 */
void rr_srvmember_follow_tick(rr_server_group_t *g)
{
	struct rr_server *srv = g->srv;
	rr_consensus_member_t cl[RR_CONSENSUS_MEMBERS_MAX];
	rr_consensus_member_t dt[RR_CONSENSUS_MEMBERS_MAX];
	rr_consensus_t *data = g->consensus;
	uint64_t follows = srv->cluster.members_index;

	if (!rr_consensus_is_leader(data) ||
	    rr_consensus_applied_term(data) != rr_consensus_term(data) || follows < g->members_index) {
		return;
	}

	size_t ncl = rr_consensus_members(srv->cluster.consensus, cl, RR_CONSENSUS_MEMBERS_MAX);
	size_t ndt = rr_consensus_members(data, dt, RR_CONSENSUS_MEMBERS_MAX);

	ncl = ncl > RR_CONSENSUS_MEMBERS_MAX ? RR_CONSENSUS_MEMBERS_MAX : ncl;
	ndt = ndt > RR_CONSENSUS_MEMBERS_MAX ? RR_CONSENSUS_MEMBERS_MAX : ndt;

	for (size_t i = 0; i < ncl; i++) {
		const rr_consensus_member_t *d = find(dt, ndt, cl[i].id);
		rr_status_t st;

		if (d == NULL) {
			st = rr_consensus_member_add(data, cl[i].id, cl[i].host, cl[i].port, cl[i].read_only,
			                             follows);
			log_refused("add", cl[i].id, st);

			return;
		}

		if (cl[i].voting && !d->voting) {
			st = rr_consensus_member_promote(data, cl[i].id, follows);
			log_refused("promote", cl[i].id, st);

			return;
		}
	}

	for (size_t i = 0; i < ndt; i++) {
		if (find(cl, ncl, dt[i].id) == NULL) {
			log_refused("remove", dt[i].id, rr_consensus_member_remove(data, dt[i].id, follows));

			return;
		}
	}
}
