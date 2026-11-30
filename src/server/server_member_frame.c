#include "ratchet/core/log.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/protocol.h"
#include "ratchet/server/server.h"
#include "server_client_internal.h"
#include "server_state_internal.h"

static void reply_ok(client_req_t *req, uint32_t request_id)
{
	rr_net_member_ok_encode(request_id, req->reply->body);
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

/*
 * Reply to the result of a consensus call. The library has the newest view of the group, so it can
 * refuse a change that the member table has not shown yet. A node that already votes is no error.
 */
static void reply_result(struct rr_server *srv, client_req_t *req, uint32_t request_id,
                         rr_status_t st, const char *action, int32_t node)
{
	if (st == RR_ERR_EXISTS && req->type == RR_NET_FRAME_MEMBER_PROMOTE) {
		reply_ok(req, request_id);
	} else if (st == RR_ERR_EXISTS) {
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_MEMBER_EXISTS);
	} else if (st == RR_ERR_NOT_FOUND) {
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_NOT_MEMBER);
	} else if (st == RR_OK) {
		RR_LOG_INFO("membership change accepted: %s node %d", action, (int) node);
		reply_ok(req, request_id);
	} else {
		RR_LOG_WARN("membership change refused: %s node %d, status %d", action, (int) node,
		            (int) st);
		rr_srvcl_reply_status(srv, st, request_id, req->reply);
	}
}

static void member_add(struct rr_server *srv, client_req_t *req, const rr_consensus_member_t *table,
                       size_t count)
{
	rr_net_member_add_t m;

	if (rr_net_member_add_decode(req->body, req->len, &m) != RR_OK) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_BAD_REQUEST);
	} else if (find_member(table, count, m.node_id) != NULL) {
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_MEMBER_EXISTS);
	} else if (count >= RR_CONSENSUS_MEMBERS_MAX) {
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_LIMIT);
	} else {
		rr_status_t st = rr_server_member_add(srv, m.node_id, m.host, m.port,
		                                      (m.flags & RR_NET_MEMBER_READ_ONLY) != 0);

		reply_result(srv, req, m.request_id, st, "add", m.node_id);
	}
}

static void member_promote(struct rr_server *srv, client_req_t *req,
                           const rr_consensus_member_t *table, size_t count)
{
	rr_net_member_change_t m = {0};

	if (rr_net_member_change_decode(req->body, req->len, &m) != RR_OK) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_BAD_REQUEST);
		return;
	}

	const rr_consensus_member_t *found = find_member(table, count, m.node_id);

	if (found == NULL) {
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_NOT_MEMBER);
	} else if (found->voting || m.node_id == srv->promoting_id) {
		reply_ok(req, m.request_id);
	} else if (!rr_server_member_caught_up(srv, m.node_id)) {
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_NOT_CAUGHT_UP);
	} else {
		reply_result(srv, req, m.request_id, rr_server_member_promote(srv, m.node_id), "promote",
		             m.node_id);
	}
}

static void member_remove(struct rr_server *srv, client_req_t *req,
                          const rr_consensus_member_t *table, size_t count)
{
	rr_net_member_change_t m;

	if (rr_net_member_change_decode(req->body, req->len, &m) != RR_OK) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_BAD_REQUEST);
	} else if (find_member(table, count, m.node_id) == NULL) {
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_NOT_MEMBER);
	} else if (m.node_id == (int32_t) srv->cfg.global.node_id) {
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_MEMBER_IS_LEADER);
	} else {
		reply_result(srv, req, m.request_id, rr_server_member_remove(srv, m.node_id), "remove",
		             m.node_id);
	}
}

void rr_srvmember_handle(struct rr_server *srv, client_req_t *req)
{
	uint32_t request_id = rr_srvcl_request_id(req->body, req->len);

	if (!rr_server_authorize(srv, req->principal, "*", RR_ACL_ADMIN)) {
		RR_LOG_WARN("a client was denied a membership change: it needs admin on all topics");
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_DENIED);
	} else if (!rr_server_is_leader(srv)) {
		rr_srvcl_redirect(srv, request_id, req->reply);
	} else {
		rr_consensus_member_t table[RR_CONSENSUS_MEMBERS_MAX];
		size_t count = rr_server_members(srv, table, RR_CONSENSUS_MEMBERS_MAX);

		if (req->type == RR_NET_FRAME_MEMBER_ADD) {
			member_add(srv, req, table, count);
		} else if (req->type == RR_NET_FRAME_MEMBER_PROMOTE) {
			member_promote(srv, req, table, count);
		} else {
			member_remove(srv, req, table, count);
		}
	}

	rr_srvcl_complete(srv, req);
}
