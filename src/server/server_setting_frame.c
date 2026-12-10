/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/log.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/protocol.h"
#include "ratchet/server/server.h"
#include "server_client_internal.h"
#include "server_state_internal.h"

static size_t voters_now(struct rr_server *srv)
{
	rr_consensus_member_t table[RR_CONSENSUS_MEMBERS_MAX];

	return rr_server_voter_count(table, rr_server_group_members(srv, RR_SERVER_CLUSTER_GROUP_ID,
	                                                            table, RR_CONSENSUS_MEMBERS_MAX));
}

void rr_srvsetting_handle(struct rr_server *srv, client_req_t *req)
{
	uint32_t request_id = rr_srvcl_request_id(req->body, req->len);
	uint16_t key = 0;
	uint64_t value = 0;
	uint64_t index = 0;
	bool restart = false;
	uint32_t id = 0;

	if (!rr_server_authorize(srv, req->principal, "*", RR_ACL_ADMIN)) {
		RR_LOG_WARN("a client was denied a cluster setting change: it needs admin on all topics");
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_DENIED);
	} else if (!rr_server_is_leader(srv, RR_SERVER_CLUSTER_GROUP_ID)) {
		rr_srvcl_redirect_group(&srv->cluster, request_id, req->reply);
	} else if (rr_net_setting_set_decode(req->body, req->len, &id, &key, &value) != RR_OK) {
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_BAD_REQUEST);
	} else if (key == RR_NET_SETTING_MIN_VOTERS && value <= RR_NET_MIN_VOTERS_MAX &&
	           value > voters_now(srv)) {
		RR_LOG_WARN("cluster setting change refused: min_voters = %llu is above the %u voters; "
		            "run add-node first",
		            (unsigned long long) value, (unsigned) voters_now(srv));
		rr_srvcl_set_error(req->reply, id, RR_NET_ERR_MIN_VOTERS_ABOVE);
	} else {
		rr_status_t st = rr_server_settings_set(srv, key, value, &index, &restart);

		if (st == RR_OK) {
			rr_net_setting_ok_encode(id, restart ? RR_NET_SETTING_OK_RESTART : 0, req->reply->body);
			req->reply->type = RR_NET_FRAME_SETTING_OK;
			req->reply->len = RR_NET_SETTING_OK_BYTES;
		} else {
			RR_LOG_WARN("cluster setting change refused, status %d (key = %u, value = %llu)",
			            (int) st, (unsigned) key, (unsigned long long) value);
			rr_srvcl_reply_status(srv, st, id, req->reply);
		}
	}

	rr_srvcl_complete(srv, req);
}
