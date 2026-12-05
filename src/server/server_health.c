#include <stdatomic.h>

#include <stdio.h>

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/clock.h"
#include "ratchet/server/server.h"
#include "ratchet/txn/apply.h"
#include "server_client_internal.h"
#include "server_state_internal.h"

/* A Raft thread that has not ticked for this long is stuck. */
#define TICK_STALE_US (5ull * 1000000ull)

/* Raft thread. Called at the start of each server tick. */
void rr_srvhealth_tick(struct rr_server *srv)
{
	uint64_t now = 0;

	if (rr_clock_monotonic_us(&now) == RR_OK) {
		atomic_store_explicit(&srv->tick_us, now, memory_order_release);
	}
}

/* Any thread. True when the Raft thread ticked before and has not ticked for TICK_STALE_US. */
bool rr_srvhealth_stale(const struct rr_server *srv)
{
	uint64_t last = atomic_load_explicit(&srv->tick_us, memory_order_acquire);
	uint64_t now = 0;

	return last != 0 && rr_clock_monotonic_us(&now) == RR_OK && now > last &&
	       now - last > TICK_STALE_US;
}

/* The health of this node. */
uint8_t rr_srvhealth_local(const struct rr_server *srv, uint32_t *reasons)
{
	int ext = rr_server_ext_health(srv);

	*reasons = 0;

	if (ext == RR_APPLY_EXT_OK) {
		return RR_NET_HEALTH_STATE_OK;
	}

	*reasons = RR_NET_HEALTH_EXT_MISSING;

	if (ext == RR_APPLY_EXT_STOPPED) {
		*reasons |= RR_NET_HEALTH_APPLY_STOPPED;
	}

	return RR_NET_HEALTH_STATE_UNHEALTHY;
}

/* Raft thread. The principal needs monitor or admin on "*". */
void rr_srvhealth_handle(struct rr_server *srv, client_req_t *req)
{
	uint32_t request_id = 0;

	if (rr_net_health_decode(req->body, req->len, &request_id) != RR_OK) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_BAD_REQUEST);
	} else if (!rr_server_authorize(srv, req->principal, "*", RR_ACL_MONITOR) &&
	           !rr_server_authorize(srv, req->principal, "*", RR_ACL_ADMIN)) {
		RR_LOG_WARN("a client was denied a health request: it needs monitor or admin");
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_DENIED);
	} else {
		rr_net_health_ok_t ok = {request_id, 0, 0};

		ok.state = rr_srvhealth_local(srv, &ok.reasons);
		rr_net_health_ok_encode(&ok, req->reply->body);
		req->reply->type = RR_NET_FRAME_HEALTH_OK;
		req->reply->len = RR_NET_HEALTH_OK_BYTES;
	}

	rr_srvcl_complete(srv, req);
}

static size_t find(const struct rr_server *srv, int32_t id)
{
	size_t i = 0;

	while (i < srv->hnode_count && srv->hnodes[i].id != id) {
		i++;
	}

	return i;
}

void rr_srvhealth_report_tick(struct rr_server *srv)
{
	uint64_t now = 0;

	if (srv->net == NULL || rr_clock_monotonic_us(&now) != RR_OK) {
		return;
	}

	uint32_t reasons = 0;
	uint8_t state = rr_srvhealth_local(srv, &reasons);
	uint8_t body[RR_NET_NODE_HEALTH_MAX];
	size_t body_len = 0;

	if (srv->hsent_us != 0 && state == srv->hsent_state && reasons == srv->hsent_reasons &&
	    now - srv->hsent_us < RR_SRVHEALTH_SEND_US) {
		return;
	}

	rr_net_node_health_t report = {.state = state, .reasons = reasons};

	if (rr_net_node_health_encode(&report, NULL, body, &body_len) != RR_OK) {
		return;
	}

	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	size_t total = rr_server_members(srv, members, RR_CONSENSUS_MEMBERS_MAX);

	for (size_t i = 0; i < total && i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		if (members[i].id == (int32_t) srv->cfg.global.node_id) {
			continue;
		}

		rr_status_t st = rr_net_peers_send_aux(srv->net, RR_SERVER_GROUP_ID, members[i].id,
		                                       RR_NET_FRAME_NODE_HEALTH, body, body_len);

		if (st != RR_OK) {
			RR_LOG_DEBUG("cannot queue the health state for node %d, status %d",
			             (int) members[i].id, (int) st);
		}
	}

	srv->hsent_state = state;
	srv->hsent_reasons = reasons;
	srv->hsent_us = now;
}

rr_status_t rr_srvhealth_on_frame(void *ctx, int32_t from, uint8_t type, const uint8_t *body,
                                  size_t len)
{
	struct rr_server *srv = ctx;
	rr_net_node_health_t report;
	rr_net_node_led_t led[RR_NET_MAX_GROUPS_MAX];
	uint64_t now = 0;

	if (type != RR_NET_FRAME_NODE_HEALTH ||
	    rr_net_node_health_decode(body, len, &report, led) != RR_OK) {
		RR_LOG_WARN("node %d sent a bad health frame", (int) from);
		return RR_ERR_INVALID;
	}

	if (rr_clock_monotonic_us(&now) != RR_OK) {
		return RR_OK;
	}

	rr_mutex_lock(&srv->extl_mu);

	size_t i = find(srv, from);

	if (i == srv->hnode_count && i < RR_CONSENSUS_MEMBERS_MAX) {
		srv->hnode_count++;
	}

	if (i < srv->hnode_count) {
		srv->hnodes[i].id = from;
		srv->hnodes[i].us = now;
		srv->hnodes[i].state = report.state;
		srv->hnodes[i].reasons = report.reasons;
	}

	rr_mutex_unlock(&srv->extl_mu);
	return RR_OK;
}

/* The report of a peer: 1 and the values when there is one, with its age in ms, else 0. */
static int peer_report(struct rr_server *srv, int32_t node, uint8_t *state, uint32_t *reasons,
                       uint64_t *age_us)
{
	uint64_t now = 0;
	int found = 0;

	rr_mutex_lock(&srv->extl_mu);

	size_t i = find(srv, node);

	if (i < srv->hnode_count && rr_clock_monotonic_us(&now) == RR_OK && now >= srv->hnodes[i].us) {
		*state = srv->hnodes[i].state;
		*reasons = srv->hnodes[i].reasons;
		*age_us = now - srv->hnodes[i].us;
		found = 1;
	}

	rr_mutex_unlock(&srv->extl_mu);
	return found;
}

int rr_server_node_health(rr_server_t *srv, int32_t node, uint8_t *state, uint32_t *reasons)
{
	uint64_t now = 0;
	int known = 0;

	if (node == (int32_t) srv->cfg.global.node_id) {
		*state = rr_srvhealth_local(srv, reasons);
		return 1;
	}

	rr_mutex_lock(&srv->extl_mu);

	size_t i = find(srv, node);

	if (i < srv->hnode_count && rr_clock_monotonic_us(&now) == RR_OK &&
	    now - srv->hnodes[i].us <= RR_SRVHEALTH_STALE_US) {
		*state = srv->hnodes[i].state;
		*reasons = srv->hnodes[i].reasons;
		known = 1;
	}

	rr_mutex_unlock(&srv->extl_mu);
	return known;
}

_Static_assert(RR_NET_NODES_MAX == RR_CONSENSUS_MEMBERS_MAX, "the wire limit is the member limit");
void rr_srvhealth_fill_row(struct rr_server *srv, const rr_consensus_member_t *m, int32_t leader,
                           rr_net_node_row_t *r)
{
	uint64_t age_us = 0;

	r->id = m->id;
	r->port = m->port;
	r->age_ms = RR_NET_NODE_AGE_NONE;
	r->state = RR_NET_NODE_STATE_UNKNOWN;
	snprintf(r->host, sizeof(r->host), "%s", m->host);
	r->flags = (uint8_t) ((m->voting ? RR_NET_NODE_VOTING : 0u) |
	                      (m->id == leader ? RR_NET_NODE_LEADER : 0u) |
	                      (m->read_only ? RR_NET_NODE_READ_ONLY : 0u));

	if (m->id == (int32_t) srv->cfg.global.node_id) {
		r->flags |= RR_NET_NODE_SELF;
		r->state = rr_srvhealth_local(srv, &r->reasons);
		r->age_ms = 0;
	} else if (peer_report(srv, m->id, &r->state, &r->reasons, &age_us) != 0) {
		r->age_ms = age_us / 1000u > 0xFFFFFFFEu ? 0xFFFFFFFEu : (uint32_t) (age_us / 1000u);

		if (age_us > RR_SRVHEALTH_STALE_US) {
			r->state = RR_NET_NODE_STATE_UNKNOWN;
			r->reasons = 0;
		}
	}
}

/* Raft thread. Any node answers from its own table. Needs monitor or admin on "*". */
void rr_srvhealth_node_list(struct rr_server *srv, client_req_t *req)
{
	uint32_t request_id = 0;
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	rr_net_node_list_ok_t *ok = NULL;
	uint8_t *buf = NULL;

	if (rr_net_node_list_decode(req->body, req->len, &request_id) != RR_OK) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_BAD_REQUEST);
	} else if (!rr_server_authorize(srv, req->principal, "*", RR_ACL_MONITOR) &&
	           !rr_server_authorize(srv, req->principal, "*", RR_ACL_ADMIN)) {
		RR_LOG_WARN("a client was denied a node list: it needs monitor or admin");
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_DENIED);
	} else if ((ok = RR_NEW(RR_MEM_NET, rr_net_node_list_ok_t)) == NULL ||
	           (buf = rr_alloc(RR_MEM_NET, RR_NET_NODE_LIST_OK_MAX)) == NULL) {
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_BUSY);
	} else {
		size_t total = rr_server_members(srv, members, RR_CONSENSUS_MEMBERS_MAX);
		int32_t leader = rr_consensus_leader_id(srv->cluster.consensus);
		size_t len = 0;

		ok->request_id = request_id;
		rr_server_settings_get(srv, &ok->settings);
		ok->count =
		    (uint32_t) (total < RR_CONSENSUS_MEMBERS_MAX ? total : RR_CONSENSUS_MEMBERS_MAX);

		for (uint32_t i = 0; i < ok->count; i++) {
			rr_srvhealth_fill_row(srv, &members[i], leader, &ok->rows[i]);
		}

		if (rr_net_node_list_ok_encode(ok, buf, &len) == RR_OK) {
			req->reply->type = RR_NET_FRAME_NODE_LIST_OK;
			req->reply->len = len;
			req->reply->big = buf;
			buf = NULL;
		} else {
			rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_INTERNAL);
		}
	}

	rr_free(buf);
	rr_free(ok);
	rr_srvcl_complete(srv, req);
}
