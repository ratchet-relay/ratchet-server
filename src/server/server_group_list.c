/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>

#include "ratchet/config/config.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/group_payload.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/protocol.h"
#include "ratchet/storage/txlog.h"
#include "ratchet/txn/apply.h"
#include "server_client_internal.h"
#include "server_state_internal.h"

_Static_assert(RR_NET_ZONE_MAX == RR_ZONE_MAX, "one zone limit on the wire and in rr.conf");
_Static_assert(RR_NET_TAGS_MAX == RR_TAGS_MAX, "one tag count limit on the wire and in rr.conf");
_Static_assert(RR_NET_TAG_MAX == RR_TAG_MAX, "one tag limit on the wire and in rr.conf");

/* The id and name of the group at index: the cluster group, then the table in id order. */
static bool group_at(const rr_apply_t *a, uint32_t index, uint32_t *id, const char **name)
{
	if (index == 0) {
		*id = RR_GROUP_CLUSTER_ID;
		*name = RR_GROUP_CLUSTER_NAME;
		return true;
	}

	const rr_meta_group_t *g = rr_apply_group_at(a, index - 1u);

	if (g == NULL) {
		return false;
	}

	*id = g->id;
	*name = g->name;
	return true;
}

static uint32_t topic_count(const rr_apply_t *a, uint32_t group_id)
{
	uint32_t n = 0;

	for (size_t i = 0; i < rr_apply_topic_count(a); i++) {
		uint32_t gid = 0;

		if (rr_apply_topic_group(a, rr_apply_topic_id_at(a, i), &gid) == RR_OK && gid == group_id) {
			n++;
		}
	}

	return n;
}

/* Members, leader, log size and the degraded flag of a group that this node runs. */
static void fill_hosted(struct rr_server *srv, const rr_server_group_t *g, rr_net_group_info_t *r)
{
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	size_t n = rr_consensus_members(g->consensus, members, RR_CONSENSUS_MEMBERS_MAX);
	int32_t leader = 0;
	uint64_t term = 0;
	uint64_t age_us = 0;
	bool degraded = !rr_srvhealth_group_leader(srv, g->id, &leader, &term, &age_us);

	r->flags |= RR_NET_GROUP_HOSTED;
	r->leader = leader;
	r->txlog_bytes = g->log != NULL ? rr_txlog_reserved_bytes(g->log) : 0;
	r->member_count = (uint8_t) (n < RR_NET_NODES_MAX ? n : RR_NET_NODES_MAX);

	for (uint8_t i = 0; i < r->member_count; i++) {
		rr_net_node_row_t *row = &r->members[i];

		rr_srvhealth_fill_row(srv, &members[i], leader, row);

		if (rr_srvhealth_group_not_open(srv, row->id, g->id)) {
			row->flags |= RR_NET_NODE_GROUP_NOT_OPEN;
		}

		if ((row->flags & RR_NET_NODE_VOTING) != 0 &&
		    (row->state == RR_NET_HEALTH_STATE_UNHEALTHY ||
		     row->state == RR_NET_NODE_STATE_UNKNOWN ||
		     (row->flags & RR_NET_NODE_GROUP_NOT_OPEN) != 0)) {
			degraded = true;
		}
	}

	if (degraded) {
		r->flags |= RR_NET_GROUP_DEGRADED;
	}

	if (rr_consensus_is_leader(g->consensus) && rr_consensus_transfer_target(g->consensus) >= 0) {
		r->flags |= RR_NET_GROUP_TRANSFER;
	}
}

/* True when this node votes in the group by the cluster table and the group is not open on it. */
static bool closed_voter(struct rr_server *srv, uint32_t group_id)
{
	uint32_t self = srv->cfg.global.node_id;
	uint64_t changed = 0;
	rr_group_members_t want;

	if (!rr_srvhealth_group_not_open(srv, (int32_t) self, group_id)) {
		return false;
	}

	const rr_group_place_t *place = rr_srvmember_place(srv, group_id, &changed);

	if (place == NULL) {
		return false;
	}

	rr_group_place_effective(place, rr_apply_members(srv->cluster.replay.apply), &want);
	return rr_group_members_votes(&want, self);
}

static void fill(struct rr_server *srv, const rr_net_group_list_t *m, rr_net_group_info_t *r)
{
	const rr_apply_t *a = srv->cluster.replay.apply;
	uint32_t id = 0;
	const char *name = NULL;

	r->request_id = m->request_id;
	r->count = (uint32_t) rr_apply_group_count(a) + 1u;
	r->index = m->index;
	r->cluster_applied = rr_consensus_applied_index(srv->cluster.consensus);

	if (!group_at(a, m->index, &id, &name)) {
		return;
	}

	snprintf(r->name, sizeof(r->name), "%s", name);

	if (id == RR_GROUP_CLUSTER_ID) {
		r->flags |= RR_NET_GROUP_CLUSTER;
	} else {
		r->topic_count = topic_count(a, id);
		r->flags |= id == RR_GROUP_DEFAULT_ID ? RR_NET_GROUP_DEFAULT : 0u;
	}

	const rr_server_group_t *g = rr_server_group_find(srv, id);

	if (g != NULL && g->consensus != NULL) {
		fill_hosted(srv, g, r);
	} else if (closed_voter(srv, id)) {
		r->flags |= RR_NET_GROUP_DEGRADED;
	}
}

void rr_srvgrouplist_handle(struct rr_server *srv, client_req_t *req)
{
	rr_net_group_list_t m;
	rr_net_group_info_t *r = RR_NEW(RR_MEM_NET, rr_net_group_info_t);
	uint8_t *buf = rr_alloc(RR_MEM_NET, RR_NET_GROUP_INFO_MAX);
	size_t len = 0;

	if (rr_net_group_list_decode(req->body, req->len, &m) != RR_OK) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_BAD_REQUEST);
	} else if (!rr_server_authorize(srv, req->principal, "*", RR_ACL_MONITOR) &&
	           !rr_server_authorize(srv, req->principal, "*", RR_ACL_ADMIN)) {
		RR_LOG_WARN("a client was denied a group list: it needs monitor or admin");
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_DENIED);
	} else if (r == NULL || buf == NULL) {
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_BUSY);
	} else {
		fill(srv, &m, r);

		if (rr_net_group_info_encode(r, buf, &len) == RR_OK) {
			req->reply->type = RR_NET_FRAME_GROUP_INFO;
			req->reply->len = len;
			req->reply->big = buf;
			buf = NULL;
		} else {
			rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_INTERNAL);
		}
	}

	rr_free(buf);
	rr_free(r);
	rr_srvcl_complete(srv, req);
}
