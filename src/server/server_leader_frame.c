/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/crypto/node_id.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/protocol.h"
#include "ratchet/server/server.h"
#include "ratchet/txn/apply.h"
#include "server_client_internal.h"
#include "server_state_internal.h"

static void reply_ok(client_req_t *req, uint32_t request_id, int32_t node_id, uint64_t term)
{
	rr_net_leader_transfer_ok_t ok = {request_id, node_id, term};

	rr_net_leader_transfer_ok_encode(&ok, req->reply->body);
	req->reply->type = RR_NET_FRAME_LEADER_TRANSFER_OK;
	req->reply->len = RR_NET_LEADER_TRANSFER_OK_BYTES;
}

/* The group when it is open here. Else NULL, with *id the group's id, or 0 when no group has it. */
static rr_server_group_t *group_named(struct rr_server *srv, const char *name, uint32_t *id)
{
	*id = 0;

	if (strcmp(name, RR_GROUP_CLUSTER_NAME) == 0) {
		return &srv->cluster;
	}

	if (rr_apply_group_find(srv->cluster.replay.apply, name, id) != RR_OK) {
		*id = 0;
		return NULL;
	}

	rr_server_group_t *g = rr_server_group_find(srv, *id);

	return g != NULL && g->consensus != NULL ? g : NULL;
}

/* A report that lets the node lead this group: ok, or degraded only by other groups not open. */
static bool healthy_for(struct rr_server *srv, const rr_server_group_t *g,
                        const rr_net_node_row_t *row)
{
	if (row->state == RR_NET_HEALTH_STATE_OK) {
		return true;
	}

	return row->state == RR_NET_HEALTH_STATE_DEGRADED &&
	       row->reasons == RR_NET_HEALTH_GROUP_NOT_OPEN &&
	       !rr_srvhealth_group_not_open(srv, row->id, g->id);
}

/* A target the transfer can finish on: such a report and every committed entry. */
static bool ready(struct rr_server *srv, const rr_server_group_t *g, const rr_consensus_member_t *m)
{
	rr_net_node_row_t row;

	rr_srvhealth_fill_row(srv, m, (int32_t) srv->cfg.global.node_id, &row);
	return healthy_for(srv, g, &row) && rr_consensus_member_match(g->consensus, m->id) >=
	                                        rr_consensus_commit_index(g->consensus);
}

/* The ready voter with the highest log index, ties by the lowest id. NULL when there is none. */
static const rr_consensus_member_t *pick(struct rr_server *srv, const rr_server_group_t *g,
                                         const rr_consensus_member_t *table, size_t count)
{
	const rr_consensus_member_t *best = NULL;
	uint64_t best_match = 0;

	for (size_t i = 0; i < count; i++) {
		const rr_consensus_member_t *m = &table[i];
		uint64_t match = rr_consensus_member_match(g->consensus, m->id);

		if (!m->voting || m->id == (int32_t) srv->cfg.global.node_id || !ready(srv, g, m)) {
			continue;
		}

		if (best == NULL || match > best_match || (match == best_match && m->id < best->id)) {
			best = m;
			best_match = match;
		}
	}

	return best;
}

static const rr_consensus_member_t *find_address(const rr_consensus_member_t *table, size_t count,
                                                 const char *host, uint16_t port)
{
	int32_t id = 0;

	if (rr_crypto_node_id(host, port, &id) != RR_OK) {
		return NULL;
	}

	for (size_t i = 0; i < count; i++) {
		if (table[i].id == id && table[i].port == port && strcmp(table[i].host, host) == 0) {
			return &table[i];
		}
	}

	return NULL;
}

static void start(struct rr_server *srv, rr_server_group_t *g, const char *name, int32_t id,
                  client_req_t *req, uint32_t request_id)
{
	uint64_t term = rr_consensus_term(g->consensus);
	rr_status_t st = rr_consensus_transfer_leader(g->consensus, id);

	if (st == RR_OK) {
		RR_LOG_INFO("leader transfer of group %s to node %d started (term %llu)", name, (int) id,
		            (unsigned long long) term);
		reply_ok(req, request_id, id, term);
	} else if (st == RR_ERR_DENIED) {
		rr_srvcl_redirect_group(g, request_id, req->reply);
	} else if (st == RR_ERR_TIMEOUT) {
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_BUSY);
	} else if (st == RR_ERR_INVALID) {
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_NOT_VOTER);
	} else if (st == RR_ERR_NOT_FOUND) {
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_NOT_MEMBER);
	} else {
		RR_LOG_WARN("leader transfer of group %s to node %d failed, status %d", name, (int) id,
		            (int) st);
		rr_srvcl_reply_status(srv, st, request_id, req->reply);
	}
}

static void transfer(struct rr_server *srv, rr_server_group_t *g, const rr_net_leader_transfer_t *m,
                     client_req_t *req)
{
	rr_consensus_member_t table[RR_CONSENSUS_MEMBERS_MAX];
	size_t count = rr_consensus_members(g->consensus, table, RR_CONSENSUS_MEMBERS_MAX);
	int32_t self = (int32_t) srv->cfg.global.node_id;

	count = count < RR_CONSENSUS_MEMBERS_MAX ? count : RR_CONSENSUS_MEMBERS_MAX;

	if (rr_consensus_transfer_target(g->consensus) >= 0) {
		rr_srvcl_set_error(req->reply, m->request_id, RR_NET_ERR_BUSY);
		return;
	}

	if (m->port == 0) {
		const rr_consensus_member_t *t = pick(srv, g, table, count);

		if (t == NULL) {
			RR_LOG_WARN("leader transfer of group %s refused: no other voter is healthy and "
			            "caught up",
			            m->group);
			rr_srvcl_set_error(req->reply, m->request_id, RR_NET_ERR_NO_CANDIDATE);
		} else {
			start(srv, g, m->group, t->id, req, m->request_id);
		}

		return;
	}

	const rr_consensus_member_t *t = find_address(table, count, m->host, m->port);

	if (t == NULL) {
		rr_srvcl_set_error(req->reply, m->request_id, RR_NET_ERR_NOT_MEMBER);
	} else if (t->id == self) {
		reply_ok(req, m->request_id, self, rr_consensus_term(g->consensus));
	} else if (!t->voting) {
		rr_srvcl_set_error(req->reply, m->request_id, RR_NET_ERR_NOT_VOTER);
	} else if (!ready(srv, g, t)) {
		RR_LOG_WARN("leader transfer of group %s refused: node %d has no report that lets it lead "
		            "the group, or lacks committed entries",
		            m->group, (int) t->id);
		rr_srvcl_set_error(req->reply, m->request_id, RR_NET_ERR_NOT_CAUGHT_UP);
	} else {
		start(srv, g, m->group, t->id, req, m->request_id);
	}
}

void rr_srvleader_handle(struct rr_server *srv, client_req_t *req)
{
	rr_net_leader_transfer_t m;

	if (rr_net_leader_transfer_decode(req->body, req->len, &m) != RR_OK) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_BAD_REQUEST);
	} else if (!rr_server_authorize(srv, req->principal, "*", RR_ACL_ADMIN)) {
		RR_LOG_WARN("a client was denied a leader transfer: it needs admin on all topics");
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_DENIED);
	} else {
		uint32_t id = 0;
		uint64_t changed = 0;
		rr_server_group_t *g = group_named(srv, m.group, &id);

		if (g == NULL && id == 0) {
			rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_NOT_FOUND);
		} else if (g == NULL && rr_srvmember_place(srv, id, &changed) != NULL) {
			rr_srvcl_redirect_elsewhere(srv, id, m.request_id, req->reply);
		} else if (g == NULL) {
			rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_BUSY);
		} else if (!rr_consensus_is_leader(g->consensus)) {
			rr_srvcl_redirect_group(g, m.request_id, req->reply);
		} else {
			transfer(srv, g, &m, req);
		}
	}

	rr_srvcl_complete(srv, req);
}
