#include <stdatomic.h>

#include "core/log.h"
#include "net/client_frame.h"
#include "net/protocol.h"
#include "platform/clock.h"
#include "server/server.h"
#include "server_client_internal.h"
#include "server_state_internal.h"
#include "txn/apply.h"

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
	if (srv->net == NULL) {
		return;
	}

	if (rr_consensus_is_leader(srv->consensus)) {
		srv->hsent_to = 0;
		return;
	}

	rr_mutex_lock(&srv->extl_mu);
	srv->hnode_count = 0;
	rr_mutex_unlock(&srv->extl_mu);

	int32_t leader = rr_consensus_leader_id(srv->consensus);
	uint64_t now = 0;

	if (leader <= 0 || rr_clock_monotonic_us(&now) != RR_OK) {
		return;
	}

	uint32_t reasons = 0;
	uint8_t state = rr_srvhealth_local(srv, &reasons);
	uint8_t body[RR_NET_NODE_HEALTH_BYTES];

	if (srv->hsent_us != 0 && leader == srv->hsent_to && state == srv->hsent_state &&
	    reasons == srv->hsent_reasons && now - srv->hsent_us < RR_SRVHEALTH_SEND_US) {
		return;
	}

	rr_status_t st = rr_net_node_health_encode(state, reasons, body);

	if (st == RR_OK) {
		st = rr_net_peers_send_aux(srv->net, leader, RR_NET_FRAME_NODE_HEALTH, body, sizeof(body));
	}

	if (st != RR_OK) {
		RR_LOG_DEBUG("cannot queue the health state for node %d, status %d", (int) leader,
		             (int) st);
	}

	srv->hsent_to = leader;
	srv->hsent_state = state;
	srv->hsent_reasons = reasons;
	srv->hsent_us = now;
}

rr_status_t rr_srvhealth_on_frame(void *ctx, int32_t from, uint8_t type, const uint8_t *body,
                                  size_t len)
{
	struct rr_server *srv = ctx;
	uint8_t state = 0;
	uint32_t reasons = 0;
	uint64_t now = 0;

	if (type != RR_NET_FRAME_NODE_HEALTH ||
	    rr_net_node_health_decode(body, len, &state, &reasons) != RR_OK) {
		RR_LOG_WARN("node %d sent a bad health frame", (int) from);
		return RR_ERR_INVALID;
	}

	if (!rr_consensus_is_leader(srv->consensus) || rr_clock_monotonic_us(&now) != RR_OK) {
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
		srv->hnodes[i].state = state;
		srv->hnodes[i].reasons = reasons;
	}

	rr_mutex_unlock(&srv->extl_mu);
	return RR_OK;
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
