#include <stdatomic.h>

#include "core/log.h"
#include "net/client_frame.h"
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
		int ext = rr_server_ext_health(srv);
		rr_net_health_ok_t ok = {request_id, RR_NET_HEALTH_STATE_OK, 0};

		if (ext != RR_APPLY_EXT_OK) {
			ok.state = RR_NET_HEALTH_STATE_UNHEALTHY;
			ok.reasons = RR_NET_HEALTH_EXT_MISSING;
		}

		if (ext == RR_APPLY_EXT_STOPPED) {
			ok.reasons |= RR_NET_HEALTH_APPLY_STOPPED;
		}

		rr_net_health_ok_encode(&ok, req->reply->body);
		req->reply->type = RR_NET_FRAME_HEALTH_OK;
		req->reply->len = RR_NET_HEALTH_OK_BYTES;
	}

	rr_srvcl_complete(srv, req);
}
