/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/consensus/consensus.h"
#include "ratchet/core/log.h"
#include "server_client_internal.h"
#include "server_clock_internal.h"

/* A request for an unknown topic waits this many election timers of the cluster group. */
#define TWAIT_ELECTIONS 2ull

bool rr_srvtwait_unknown(struct rr_server *srv, client_req_t *req, uint32_t request_id)
{
	rr_server_group_t *cl = &srv->cluster;
	uint64_t now = 0;

	if (req->cluster_read || cl->consensus == NULL) {
		return false;
	}

	if (rr_srvclock_us(&now) != RR_OK || rr_srvread_ask(cl, &req->index) != RR_OK) {
		RR_LOG_WARN("a request for a topic this node does not know is not checked against the "
		            "cluster leader: no read index");
		return false;
	}

	req->cluster_read = true;
	req->request_id = request_id;
	req->deadline_us =
	    now + TWAIT_ELECTIONS * rr_consensus_election_timer_ms(cl->consensus) * 1000ull;
	req->wait_next = NULL;

	if (srv->twait_tail != NULL) {
		srv->twait_tail->wait_next = req;
	} else {
		srv->twait_head = req;
	}

	srv->twait_tail = req;
	return true;
}

void rr_srvtwait_tick(struct rr_server *srv)
{
	rr_server_group_t *cl = &srv->cluster;
	client_req_t **link = &srv->twait_head;
	client_req_t *tail = NULL;
	client_req_t *ready = NULL;
	client_req_t **ready_end = &ready;
	uint64_t now = 0;

	if (*link == NULL || rr_srvclock_us(&now) != RR_OK) {
		return;
	}

	while (*link != NULL) {
		client_req_t *req = *link;
		bool current = rr_srvread_current(cl, req->index);

		if (!current && now < req->deadline_us) {
			tail = req;
			link = &req->wait_next;
			continue;
		}

		*link = req->wait_next;
		req->wait_next = NULL;

		if (current) {
			*ready_end = req;
			ready_end = &req->wait_next;
			continue;
		}

		uint16_t code = RR_NET_ERR_NO_LEADER;

		if (rr_srvread_answered(cl, req->index)) {
			RR_LOG_WARN("a request was refused: this node did not apply the cluster read index in "
			            "time to look its topic up");
			code = RR_NET_ERR_BUSY;
		} else {
			RR_LOG_WARN("a request was refused: no cluster leader confirmed a read index in time "
			            "to look its topic up");
		}

		rr_srvcl_set_error(req->reply, req->request_id, code);
		rr_srvcl_complete(srv, req);
	}

	srv->twait_tail = tail;

	/* Run them after the list is whole again: a request may wait once more on a data group. */
	while (ready != NULL) {
		client_req_t *req = ready;

		ready = req->wait_next;
		req->wait_next = NULL;
		rr_srvcl_dispatch(srv, req);
	}
}

void rr_srvtwait_close(struct rr_server *srv)
{
	while (srv->twait_head != NULL) {
		client_req_t *req = srv->twait_head;

		srv->twait_head = req->wait_next;
		rr_srvcl_set_error(req->reply, req->request_id, RR_NET_ERR_BUSY);
		rr_srvcl_complete(srv, req);
	}

	srv->twait_tail = NULL;
}
