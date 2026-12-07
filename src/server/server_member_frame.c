/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/crypto/node_id.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/protocol.h"
#include "ratchet/server/server.h"
#include "server_client_internal.h"
#include "server_state_internal.h"

static void reply_ok(client_req_t *req, uint32_t request_id, int32_t node_id)
{
	rr_net_member_ok_encode(request_id, node_id, req->reply->body);
	req->reply->type = RR_NET_FRAME_MEMBER_OK;
	req->reply->len = RR_NET_MEMBER_OK_BYTES;
}

static const rr_consensus_member_t *find_member(const rr_consensus_member_t *table, size_t count,
                                                int32_t id)
{
	for (size_t i = 0; i < count && i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		if (table[i].id == id) {
			return &table[i];
		}
	}

	return NULL;
}

static bool same_address(const rr_consensus_member_t *m, const char *host, uint16_t port)
{
	return m->port == port && strcmp(m->host, host) == 0;
}

/*
 * Reply to the result of a consensus call. The library has the newest view of the group, so it can
 * refuse a change that the member table has not shown yet. A node that already votes is no error.
 */
static void reply_result(struct rr_server *srv, client_req_t *req, uint32_t request_id,
                         rr_status_t st, const char *action, int32_t node)
{
	if (st == RR_ERR_EXISTS && req->type == RR_NET_FRAME_MEMBER_PROMOTE) {
		reply_ok(req, request_id, node);
	} else if (st == RR_ERR_EXISTS) {
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_MEMBER_EXISTS);
	} else if (st == RR_ERR_NOT_FOUND) {
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_NOT_MEMBER);
	} else if (st == RR_OK) {
		RR_LOG_INFO("membership change accepted: %s node %d", action, (int) node);
		reply_ok(req, request_id, node);
	} else {
		RR_LOG_WARN("membership change refused: %s node %d, status %d", action, (int) node,
		            (int) st);
		rr_srvcl_reply_status(srv, st, request_id, req->reply);
	}
}

/* An id that another address already holds: the two addresses hash to the same node id. */
static void reply_conflict(client_req_t *req, uint32_t request_id,
                           const rr_consensus_member_t *held, const char *host, uint16_t port)
{
	RR_LOG_WARN("membership change refused: node id %d of %s:%u is held by %s:%u, change a host or "
	            "a port",
	            (int) held->id, host, (unsigned) port, held->host, (unsigned) held->port);
	rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_MEMBER_ID_CONFLICT);
}

static void member_add(struct rr_server *srv, client_req_t *req, const rr_consensus_member_t *table,
                       size_t count)
{
	rr_net_member_add_t m;
	int32_t id = 0;

	if (rr_net_member_add_decode(req->body, req->len, &m) != RR_OK ||
	    rr_crypto_node_id(m.host, m.port, &id) != RR_OK) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_BAD_REQUEST);
		return;
	}

	const rr_consensus_member_t *held = find_member(table, count, id);

	if (held != NULL && !same_address(held, m.host, m.port)) {
		reply_conflict(req, m.request_id, held, m.host, m.port);
	} else if (held != NULL) {
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_MEMBER_EXISTS);
	} else if (count >= RR_CONSENSUS_MEMBERS_MAX) {
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_LIMIT);
	} else {
		rr_status_t st =
		    rr_server_member_add(srv, id, m.host, m.port, (m.flags & RR_NET_MEMBER_READ_ONLY) != 0);

		reply_result(srv, req, m.request_id, st, "add", id);
	}
}

/* Decode a change and find the member of that address. A row of another address is no member. */
static bool find_change(client_req_t *req, const rr_consensus_member_t *table, size_t count,
                        rr_net_member_change_t *m, int32_t *id, const rr_consensus_member_t **found)
{
	if (rr_net_member_change_decode(req->body, req->len, m) != RR_OK ||
	    rr_crypto_node_id(m->host, m->port, id) != RR_OK) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_BAD_REQUEST);
		return false;
	}

	*found = find_member(table, count, *id);

	if (*found == NULL || !same_address(*found, m->host, m->port)) {
		rr_srvcl_set_error(req->reply, m->request_id, RR_NET_ERR_NOT_MEMBER);
		return false;
	}

	return true;
}

static void member_promote(struct rr_server *srv, client_req_t *req,
                           const rr_consensus_member_t *table, size_t count)
{
	rr_net_member_change_t m = {0};
	const rr_consensus_member_t *found = NULL;
	int32_t id = 0;

	if (!find_change(req, table, count, &m, &id, &found)) {
		return;
	}

	if (found->voting || id == srv->promoting_id) {
		reply_ok(req, m.request_id, id);
	} else if (!rr_server_member_caught_up(srv, id)) {
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_NOT_CAUGHT_UP);
	} else {
		reply_result(srv, req, m.request_id, rr_server_member_promote(srv, id), "promote", id);
	}
}

static void member_remove(struct rr_server *srv, client_req_t *req,
                          const rr_consensus_member_t *table, size_t count)
{
	rr_net_member_change_t m = {0};
	const rr_consensus_member_t *found = NULL;
	int32_t id = 0;

	if (!find_change(req, table, count, &m, &id, &found)) {
		return;
	}

	size_t voters = rr_server_voter_count(table, count);
	uint32_t group_id = 0;

	if (found->voting && voters <= srv->cfg.global.min_voters) {
		RR_LOG_WARN(
		    "membership change refused: remove node %d would leave %u voters (min_voters = %u)",
		    (int) id, (unsigned) (voters - 1u), (unsigned) srv->cfg.global.min_voters);
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_MIN_VOTERS_FLOOR);
	} else if (id == (int32_t) srv->cfg.global.node_id ||
	           id == rr_consensus_leader_id(srv->data.consensus)) {
		/* The data group follows the change and cannot remove its own leader. */
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_MEMBER_IS_LEADER);
	} else if (rr_server_member_leads_group(srv, id, &group_id)) {
		/* A dropped node never applies its removal, so it would keep leading the group. */
		RR_LOG_WARN("membership change refused: node %d leads data group %u", (int) id,
		            (unsigned) group_id);
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_MEMBER_IS_LEADER);
	} else {
		reply_result(srv, req, m.request_id, rr_server_member_remove(srv, id), "remove", id);
	}
}

void rr_srvmember_handle(struct rr_server *srv, client_req_t *req)
{
	uint32_t request_id = rr_srvcl_request_id(req->body, req->len);

	if (!rr_server_authorize(srv, req->principal, "*", RR_ACL_ADMIN)) {
		RR_LOG_WARN("a client was denied a membership change: it needs admin on all topics");
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_DENIED);
	} else if (!rr_server_cluster_is_leader(srv)) {
		rr_srvcl_redirect_group(&srv->cluster, request_id, req->reply);
	} else {
		rr_consensus_member_t table[RR_CONSENSUS_MEMBERS_MAX];
		size_t count = rr_server_members(srv, table, RR_CONSENSUS_MEMBERS_MAX);

		rr_server_floor_warn(srv->cfg.global.min_voters, rr_server_voter_count(table, count));

		if (req->type == RR_NET_FRAME_MEMBER_ADD && !rr_srvfounding_applied(srv)) {
			rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_BUSY);
		} else if (req->type == RR_NET_FRAME_MEMBER_ADD) {
			member_add(srv, req, table, count);
		} else if (req->type == RR_NET_FRAME_MEMBER_PROMOTE) {
			member_promote(srv, req, table, count);
		} else {
			member_remove(srv, req, table, count);
		}
	}

	rr_srvcl_complete(srv, req);
}
