/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/limits.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/net/client.h"
#include "ratchet/server/server.h"
#include "ratchet/txn/apply.h"
#include "server_client_internal.h"
#include "server_clock_internal.h"

_Static_assert(RR_NET_PRINCIPAL_MAX == RR_PRINCIPAL_MAX, "one principal size on both sides");

uint32_t rr_srvcl_request_id(const uint8_t *body, size_t len)
{
	return len >= 4 ? rr_get_le32(body) : 0;
}

void rr_srvcl_set_error(rr_net_client_reply_t *r, uint32_t request_id, uint16_t code)
{
	rr_net_error_t e = {request_id, code};

	r->type = RR_NET_FRAME_ERROR;
	rr_net_error_encode(&e, r->body);
	r->len = RR_NET_ERROR_BYTES;
}

void rr_srvcl_set_end(rr_net_client_reply_t *r)
{
	r->type = 0;
	r->len = 0;
	r->end = true;
}

struct rr_srvcl_waiter {
	rr_mutex_t mu;
	rr_cond_t cv;
	bool done; /* under mu */
};

void rr_srvcl_complete(struct rr_server *srv, client_req_t *req)
{
	if (req->net != NULL && (req->ext_run || req->sample_run)) {
		rr_srvwork_post(srv, req);
		return;
	}

	if (req->net != NULL) {
		req->net->admitted = req->admitted;
		req->net->cls = req->cls;
		rr_net_client_complete(req->net);
		return;
	}

	rr_srvcl_waiter_t *w = req->waiter;

	if (rr_mutex_lock(&w->mu) != RR_OK) {
		RR_LOG_ERROR("cannot answer a client request: the lock failed");
		return;
	}

	w->done = true;

	rr_status_t st = rr_cond_signal(&w->cv);

	RR_UNUSED(st);
	st = rr_mutex_unlock(&w->mu);
	RR_UNUSED(st);
}

/* Fill reply with a REDIRECT to the member of the group. False when it has no usable address. */
static bool redirect_frame(uint64_t term, uint32_t group_id, uint8_t role, uint32_t request_id,
                           rr_net_client_reply_t *reply, const rr_consensus_member_t *m)
{
	rr_net_redirect_t r = {0};
	size_t len = 0;

	if (m->port == 0 || strlen(m->host) > RR_NET_HOST_MAX) {
		return false;
	}

	r.request_id = request_id;
	r.term = term;
	r.group_id = group_id;
	r.role = role;
	r.port = m->port;
	memcpy(r.host, m->host, strlen(m->host));

	if (rr_net_redirect_encode(&r, reply->body, &len) != RR_OK) {
		return false;
	}

	reply->type = RR_NET_FRAME_REDIRECT;
	reply->len = len;
	return true;
}

/* Point the client at the leader of the group, or tell it that no leader is known. */
void rr_srvcl_redirect_group(rr_server_group_t *g, uint32_t request_id,
                             rr_net_client_reply_t *reply)
{
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	int32_t leader = rr_consensus_leader_id(g->consensus);
	size_t count = rr_consensus_members(g->consensus, members, RR_CONSENSUS_MEMBERS_MAX);

	for (size_t i = 0; leader >= 0 && i < count && i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		if (members[i].id == leader &&
		    redirect_frame(rr_consensus_term(g->consensus), g->id, RR_NET_REDIRECT_LEADER,
		                   request_id, reply, &members[i])) {
			return;
		}
	}

	rr_srvcl_set_error(reply, request_id, RR_NET_ERR_NO_LEADER);
}

/* A node to send a client to for the group: address, recent report, not unhealthy, group open. */
static bool member_usable(struct rr_server *srv, const rr_consensus_member_t *m, uint32_t group_id)
{
	uint8_t state = 0;
	uint32_t reasons = 0;

	return m->port != 0 && strlen(m->host) <= RR_NET_HOST_MAX &&
	       rr_server_node_health(srv, m->id, &state, &reasons) != 0 &&
	       state != RR_NET_HEALTH_STATE_UNHEALTHY &&
	       ((reasons & RR_NET_HEALTH_GROUP_NOT_OPEN) == 0 ||
	        !rr_srvhealth_group_not_open(srv, m->id, group_id));
}

/*
 * The group lists this node and is not open here. A writer goes to the reported leader, else to
 * another usable member; a reader to a usable member that does not lead, else to the leader. BUSY
 * with none, not NO_LEADER: the state can last, and a client must not wait on this node for it.
 */
static void redirect_closed(struct rr_server *srv, uint32_t group_id, bool reader,
                            uint32_t request_id, rr_net_client_reply_t *reply)
{
	static uint32_t next; /* Raft thread only */
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	size_t pick[RR_CONSENSUS_MEMBERS_MAX];
	rr_group_members_t want = {0};
	uint64_t changed = 0;
	int32_t leader = 0;
	uint64_t term = 0;
	uint64_t age_us = 0;
	size_t found = 0;
	size_t lead_at = RR_CONSENSUS_MEMBERS_MAX;
	const rr_group_place_t *place = rr_srvmember_place(srv, group_id, &changed);
	size_t count = rr_consensus_members(srv->cluster.consensus, members, RR_CONSENSUS_MEMBERS_MAX);

	/* Before the founding list no node opens a data group: there is no member to send it to. */
	if (!rr_srvfounding_applied(srv)) {
		rr_srvcl_set_error(reply, request_id, RR_NET_ERR_NO_LEADER);
		return;
	}

	if (place != NULL) {
		rr_group_place_effective(place, rr_apply_members(srv->cluster.replay.apply), &want);
	}

	if (!rr_srvhealth_group_leader(srv, group_id, &leader, &term, &age_us)) {
		leader = -1;
		term = 0;
	}

	for (size_t i = 0; i < count && i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		if (rr_group_members_find(&want, (uint32_t) members[i].id) < 0 ||
		    members[i].id == (int32_t) srv->cfg.global.node_id) {
			continue;
		}

		if (members[i].id == leader) {
			lead_at = i;
		} else if (member_usable(srv, &members[i], group_id)) {
			pick[found++] = i;
		}
	}

	bool to_leader = lead_at < RR_CONSENSUS_MEMBERS_MAX &&
	                 (!reader || (found == 0 && member_usable(srv, &members[lead_at], group_id)));

	if (to_leader && redirect_frame(term, group_id, RR_NET_REDIRECT_LEADER, request_id, reply,
	                                &members[lead_at])) {
		return;
	}

	if (found == 0 || !redirect_frame(term, group_id, RR_NET_REDIRECT_MEMBER, request_id, reply,
	                                  &members[pick[next++ % found]])) {
		rr_srvcl_set_error(reply, request_id, RR_NET_ERR_BUSY);
	}
}

void rr_srvcl_redirect_elsewhere(struct rr_server *srv, uint32_t group_id, uint32_t request_id,
                                 rr_net_client_reply_t *reply)
{
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	int32_t leader = 0;
	uint64_t term = 0;
	uint64_t age_us = 0;
	size_t count = 0;

	if (rr_srvmember_listed(srv, group_id, srv->cfg.global.node_id)) {
		redirect_closed(srv, group_id, false, request_id, reply);
		return;
	}

	if (rr_srvhealth_group_leader(srv, group_id, &leader, &term, &age_us)) {
		count = rr_consensus_members(srv->cluster.consensus, members, RR_CONSENSUS_MEMBERS_MAX);
	}

	for (size_t i = 0; i < count && i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		if (members[i].id == leader && redirect_frame(term, group_id, RR_NET_REDIRECT_LEADER,
		                                              request_id, reply, &members[i])) {
			return;
		}
	}

	rr_srvcl_set_error(reply, request_id, RR_NET_ERR_NO_LEADER);
}

void rr_srvcl_redirect_member(struct rr_server *srv, uint32_t group_id, uint32_t request_id,
                              rr_net_client_reply_t *reply)
{
	static uint32_t next; /* Raft thread only */
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	size_t pick[RR_CONSENSUS_MEMBERS_MAX];
	rr_group_members_t want = {0};
	uint64_t changed = 0;
	int32_t leader = 0;
	uint64_t term = 0;
	uint64_t age_us = 0;
	size_t found = 0;
	const rr_group_place_t *place = rr_srvmember_place(srv, group_id, &changed);
	size_t count = rr_consensus_members(srv->cluster.consensus, members, RR_CONSENSUS_MEMBERS_MAX);

	if (rr_srvmember_listed(srv, group_id, srv->cfg.global.node_id)) {
		redirect_closed(srv, group_id, true, request_id, reply);
		return;
	}

	if (place != NULL) {
		rr_group_place_effective(place, rr_apply_members(srv->cluster.replay.apply), &want);
	}

	for (size_t i = 0; i < count && i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		if (rr_group_members_find(&want, (uint32_t) members[i].id) >= 0 &&
		    member_usable(srv, &members[i], group_id)) {
			pick[found++] = i;
		}
	}

	if (!rr_srvhealth_group_leader(srv, group_id, &leader, &term, &age_us)) {
		leader = 0;
		term = 0;
	}

	const rr_consensus_member_t *to = found != 0 ? &members[pick[next++ % found]] : NULL;
	uint8_t role = to != NULL && to->id == leader ? RR_NET_REDIRECT_LEADER : RR_NET_REDIRECT_MEMBER;

	if (to == NULL || !redirect_frame(term, group_id, role, request_id, reply, to)) {
		rr_srvcl_redirect_elsewhere(srv, group_id, request_id, reply);
	}
}

bool rr_srvcl_consumer_redirect(rr_server_group_t *g, uint32_t request_id,
                                rr_net_client_reply_t *reply)
{
	static uint32_t next; /* Raft thread only */
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	size_t pick[RR_CONSENSUS_MEMBERS_MAX];
	size_t voting = 0;
	size_t found = 0;
	int32_t leader = rr_consensus_leader_id(g->consensus);

	if (!rr_consensus_is_leader(g->consensus)) {
		return false;
	}

	size_t count = rr_consensus_members(g->consensus, members, RR_CONSENSUS_MEMBERS_MAX);

	for (size_t i = 0; i < count && i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		voting += members[i].voting != 0 ? 1u : 0u;

		if (members[i].id != leader && member_usable(g->srv, &members[i], g->id)) {
			pick[found++] = i;
		}
	}

	if (voting <= 1 || found == 0) {
		return false;
	}

	return redirect_frame(rr_consensus_term(g->consensus), g->id, RR_NET_REDIRECT_MEMBER,
	                      request_id, reply, &members[pick[next++ % found]]);
}

void rr_srvcl_reply_status(struct rr_server *srv, rr_status_t st, uint32_t request_id,
                           rr_net_client_reply_t *reply)
{
	switch (st) {
		case RR_ERR_EXISTS:
			rr_srvcl_set_error(reply, request_id, RR_NET_ERR_TOPIC_EXISTS);
			break;
		case RR_ERR_INVALID:
			rr_srvcl_set_error(reply, request_id, RR_NET_ERR_BAD_REQUEST);
			break;
		case RR_ERR_CONFLICT:
			rr_srvcl_set_error(reply, request_id, RR_NET_ERR_ACL_VERSION);
			break;
		case RR_ERR_NOT_FOUND:
			rr_srvcl_set_error(reply, request_id, RR_NET_ERR_NOT_FOUND);
			break;
		case RR_ERR_LIMIT:
			rr_srvcl_set_error(reply, request_id, RR_NET_ERR_LIMIT);
			break;
		case RR_ERR_EXT_MISSING:
			rr_srvcl_set_error(reply, request_id, RR_NET_ERR_EXT_MISSING);
			break;
		case RR_ERR_DENIED:
			rr_srvcl_redirect_group(&srv->cluster, request_id, reply);
			break;
		case RR_ERR_TIMEOUT:
		case RR_ERR_NOMEM:
			rr_srvcl_set_error(reply, request_id, RR_NET_ERR_BUSY);
			break;
		default:
			rr_srvcl_set_error(reply, request_id, RR_NET_ERR_INTERNAL);
			break;
	}
}

static uint8_t encryption_of(uint8_t wire)
{
	switch (wire) {
		case RR_NET_ENC_ON:
			return RR_SERVER_TOPIC_ENC_ON;
		case RR_NET_ENC_OFF:
			return RR_SERVER_TOPIC_ENC_OFF;
		default:
			return RR_SERVER_TOPIC_ENC_DEFAULT;
	}
}

/* Raft thread. One request that waits for its log entry holds cl_pending: others get BUSY. */
bool rr_srvcl_pending_busy(struct rr_server *srv, client_req_t *req)
{
	if (srv->cl_pending == NULL) {
		return false;
	}

	rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len), RR_NET_ERR_BUSY);
	rr_srvcl_complete(srv, req);
	return true;
}

/*
 * Raft thread. pending_busy for a change of the cluster table: a node that does not lead redirects
 * it, so a deposed leader with an old change still waiting does not answer BUSY for all others.
 */
static bool change_busy(struct rr_server *srv, client_req_t *req)
{
	if (srv->cl_pending == NULL || rr_consensus_is_leader(srv->cluster.consensus)) {
		return rr_srvcl_pending_busy(srv, req);
	}

	rr_srvcl_redirect_group(&srv->cluster, rr_srvcl_request_id(req->body, req->len), req->reply);
	rr_srvcl_complete(srv, req);
	return true;
}

/* The outcome of a change in cl_pending is not known here: no reply, and the host call says so. */
static void pending_unknown(client_req_t *req)
{
	rr_srvcl_set_end(req->reply);

	if (req->type == RR_SRVCL_EXT_PROPOSE) {
		req->propose->status = RR_EXT_PROPOSE_UNKNOWN;
	} else if (req->type == RR_SRVCL_EXT_FILE) {
		req->propose->status = RR_EXT_FILE_UNKNOWN;
	}
}

/* Raft thread. The cluster entry at req->index is proposed: wait in cl_pending for its outcome. */
void rr_srvcl_pending_wait(struct rr_server *srv, client_req_t *req)
{
	req->lost = false;
	req->settling = false;
	rr_apply_watch(srv->cluster.replay.apply, req->index);
	srv->cl_pending = req;
}

/* Raft thread. Either answers the request or leaves it in cl_pending. */
static void handle_topic_create(struct rr_server *srv, client_req_t *req)
{
	rr_net_topic_create_t m;
	rr_server_topic_spec_t spec = {0};

	if (change_busy(srv, req)) {
		return;
	}

	if (rr_net_topic_create_decode(req->body, req->len, &m) != RR_OK ||
	    m.encryption > RR_NET_ENC_OFF) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_BAD_REQUEST);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (!rr_server_authorize(srv, req->principal, m.name, RR_ACL_ADMIN)) {
		RR_LOG_WARN("a client was denied a topic create: no ACL rule gives it admin on the topic");
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_DENIED);
		rr_srvcl_complete(srv, req);
		return;
	}

	spec.name = m.name;
	spec.partition_count = m.partition_count;
	spec.segment_bytes = m.segment_bytes;
	spec.max_message_bytes = m.max_message_bytes;
	spec.retention_ms = m.retention_ms;
	spec.encryption = encryption_of(m.encryption);
	spec.extension_count = m.exts.count;
	spec.force = m.force;
	spec.group = m.group[0] != '\0' ? m.group : NULL;
	spec.create_group = m.new_group;

	for (size_t i = 0; i < m.exts.count; i++) {
		spec.extensions[i] = m.exts.name[i];
	}

	rr_status_t st = rr_server_topic_create(srv, &spec, &req->topic_id, &req->index);
	uint32_t id = 0;

	if (st == RR_ERR_DENIED) {
		rr_srvcl_redirect_group(&srv->cluster, m.request_id, req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	/* The topic name is free, so the group name is the one that is taken. */
	if (st == RR_ERR_EXISTS &&
	    rr_apply_find_topic_name(srv->cluster.replay.apply, m.name, &id) != RR_OK) {
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_GROUP_EXISTS);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (st != RR_OK) {
		rr_srvcl_reply_status(srv, st, m.request_id, req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	req->request_id = m.request_id;
	memcpy(req->name, m.name, strlen(m.name) + 1u);
	rr_srvcl_pending_wait(srv, req);
}

/* Raft thread. The ACL change is applied: tell the client what the apply did with it. */
static void answer_acl(struct rr_server *srv, client_req_t *req, rr_status_t st)
{
	if (st == RR_OK) {
		rr_net_acl_ok_t ok = {req->request_id, rr_server_acl_version(srv), req->index};

		rr_net_acl_ok_encode(&ok, req->reply->body);
		req->reply->type = RR_NET_FRAME_ACL_OK;
		req->reply->len = RR_NET_ACL_OK_BYTES;
	} else {
		rr_srvcl_reply_status(srv, st, req->request_id, req->reply);
	}
}

/*
 * The definition of a topic: from its group on this node, or from the cluster table when this node
 * does not run the group. *group is the apply of that group, NULL then.
 */
static bool topic_def(const struct rr_server *srv, uint32_t topic_id, rr_topic_def_t *def,
                      const rr_apply_t **group)
{
	const rr_server_group_t *g = rr_srvtopic_group(srv, topic_id);

	*group = g != NULL ? g->replay.apply : NULL;

	if (g != NULL) {
		return rr_apply_topic_def(g->replay.apply, topic_id, def) == RR_OK;
	}

	return rr_apply_topic_def(srv->cluster.replay.apply, topic_id, def) == RR_OK &&
	       rr_srvmember_elsewhere(srv, def->group_id);
}

/* Raft thread. The topic create is applied: st is what the apply did with it. */
static void answer_topic(struct rr_server *srv, client_req_t *req, rr_status_t st)
{
	if (st == RR_OK) {
		rr_net_topic_create_ok_t ok = {req->request_id, req->topic_id, req->index};

		rr_net_topic_create_ok_encode(&ok, req->reply->body);
		req->reply->type = RR_NET_FRAME_TOPIC_CREATE_OK;
		req->reply->len = RR_NET_TOPIC_CREATE_OK_BYTES;
	} else if (st == RR_ERR_EXISTS) {
		rr_srvcl_set_error(req->reply, req->request_id, RR_NET_ERR_TOPIC_EXISTS);
	} else if (st == RR_ERR_CONFLICT) {
		rr_srvcl_set_error(req->reply, req->request_id, RR_NET_ERR_GROUP_EXISTS);
	} else {
		rr_srvcl_reply_status(srv, st == RR_ERR_NOT_FOUND ? RR_ERR_INVALID : st, req->request_id,
		                      req->reply);
	}
}

static void answer_drop(struct rr_server *srv, client_req_t *req, rr_status_t st);
static void answer_alter(struct rr_server *srv, client_req_t *req, rr_status_t st);
static void answer_ext(struct rr_server *srv, client_req_t *req, rr_status_t st);

/*
 * Raft thread. A topic change waits, after its cluster entry is applied, for the data group of this
 * node to follow it, so a publish right after the answer finds it here. At most CLIENT_SETTLE_US:
 * a held-out or lagging data group must not hold an answer that the cluster table already gives.
 */
static bool pending_settled(const struct rr_server *srv, client_req_t *req)
{
	uint64_t now = 0;

	if ((req->type != RR_NET_FRAME_TOPIC_CREATE && req->type != RR_NET_FRAME_TOPIC_DROP &&
	     req->type != RR_NET_FRAME_TOPIC_ALTER && req->type != RR_NET_FRAME_TOPIC_EXT &&
	     req->type != RR_SRVCL_EXT_PROPOSE) ||
	    rr_server_topic_settled(srv, req->index, req->topic_id) || rr_srvclock_us(&now) != RR_OK) {
		return true;
	}

	if (!req->settling) {
		req->settling = true;
		req->settle_start_us = now;
	}

	return now - req->settle_start_us >= CLIENT_SETTLE_US;
}

/* Raft thread. Answer a cluster change from the outcome that the apply kept for its entry. */
static void answer_change(struct rr_server *srv, client_req_t *req)
{
	rr_status_t st = RR_OK;

	if (!rr_apply_watch_result(srv->cluster.replay.apply, &st)) {
		RR_LOG_WARN("the outcome of a change at log index %llu is not known here (a checkpoint "
		            "covered it): the client connection ends with no answer",
		            (unsigned long long) req->index);
		pending_unknown(req);
		return;
	}

	if (req->type == RR_NET_FRAME_TOPIC_CREATE) {
		answer_topic(srv, req, st);
	} else if (req->type == RR_NET_FRAME_TOPIC_DROP) {
		answer_drop(srv, req, st);
	} else if (req->type == RR_NET_FRAME_TOPIC_ALTER) {
		answer_alter(srv, req, st);
	} else if (req->type == RR_NET_FRAME_TOPIC_EXT) {
		answer_ext(srv, req, st);
	} else if (req->type == RR_SRVCL_EXT_PROPOSE) {
		rr_srvextcmd_propose_answer(srv, req, st);
	} else if (req->type == RR_SRVCL_EXT_FILE) {
		rr_srvextfile_answer(srv, req, st);
	} else {
		answer_acl(srv, req, st);
	}
}

void rr_srvcl_log_cut(rr_server_group_t *g, uint64_t from_index)
{
	struct rr_server *srv = g->srv;

	for (client_req_t *req = g->cl_wait_head; req != NULL; req = req->wait_next) {
		req->lost = req->lost || req->index >= from_index;
	}

	/* A SEEK waits in the data group, has no index and checks the cursor itself. */
	if (g == &srv->cluster && srv->cl_pending != NULL && srv->cl_pending->index >= from_index) {
		srv->cl_pending->lost = true;
	}
}

/*
 * Raft thread. Answer the pending request once its entry is applied, with no deadline: an entry in
 * the log is applied here or cut (lost). Only a cut entry answers BUSY: it was not taken.
 */
static void check_pending(struct rr_server *srv)
{
	client_req_t *req = srv->cl_pending;

	if (req == NULL) {
		return;
	}

	if (req->type == RR_NET_FRAME_SUBSCRIBE) {
		rr_srvsub_start_answer(srv, req);
		return;
	}

	if (req->type == RR_NET_FRAME_SEEK) {
		if (!rr_srvsub_seek_answer(srv, req)) {
			return;
		}
	} else if (req->lost) {
		rr_srvcl_set_error(req->reply, req->request_id, RR_NET_ERR_BUSY);
	} else if (rr_consensus_applied_index(srv->cluster.consensus) < req->index ||
	           !pending_settled(srv, req)) {
		return;
	} else {
		answer_change(srv, req);
	}

	srv->cl_pending = NULL;
	rr_srvcl_complete(srv, req);
}

/*
 * Raft thread. A caller without full admin changes only rules in the scope of its admin rules, as
 * the leader's table has them. False with the reply set when the change may not go ahead.
 */
static bool acl_change_scoped(struct rr_server *srv, client_req_t *req,
                              const rr_net_acl_change_t *m)
{
	uint32_t row = 0;

	if (!rr_consensus_is_leader(srv->cluster.consensus)) {
		rr_srvcl_redirect_group(&srv->cluster, m->request_id, req->reply);
		return false;
	}

	rr_status_t st = rr_srvacl_change_in_scope(srv, req->principal, &m->change, &row);
	const rr_acl_rule_t *rule = &m->change.rows[row].rule;

	if (st == RR_ERR_DENIED) {
		RR_LOG_WARN("a client was denied an ACL change: row %u (%s) is outside the topic patterns "
		            "it has admin on",
		            (unsigned) row + 1u, rule->topic[0] != '\0' ? rule->topic : "remove principal");
		rr_srvcl_set_error(req->reply, m->request_id, RR_NET_ERR_DENIED);
		return false;
	}

	if (st == RR_ERR_INVALID) {
		RR_LOG_WARN("an ACL change was refused: row %u (%s) grants monitor, which only a full "
		            "admin grants, on \"*\"",
		            (unsigned) row + 1u, rule->topic);
		rr_srvcl_set_error(req->reply, m->request_id, RR_NET_ERR_BAD_REQUEST);
		return false;
	}

	if (st != RR_OK) {
		rr_srvcl_set_error(req->reply, m->request_id, RR_NET_ERR_BUSY);
		return false;
	}

	if (rr_srvacl_drops_own_admin(srv, req->principal, &m->change)) {
		RR_LOG_WARN("an ACL change removes every rule that gives its caller admin: only a full "
		            "admin can give it back");
	}

	return true;
}

/* Raft thread. An ACL batch, full or scoped. Waits in cl_pending like a create. */
static void handle_acl_change(struct rr_server *srv, client_req_t *req)
{
	if (change_busy(srv, req)) {
		return;
	}

	rr_net_acl_change_t *m = RR_NEW(RR_MEM_TXN, rr_net_acl_change_t);

	if (m == NULL) {
		rr_srvcl_reply_status(srv, RR_ERR_NOMEM, rr_srvcl_request_id(req->body, req->len),
		                      req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (rr_net_acl_change_decode(req->body, req->len, m) != RR_OK) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_BAD_REQUEST);
		rr_srvcl_complete(srv, req);
		goto cleanup;
	}

	if (!rr_server_authorize(srv, req->principal, "*", RR_ACL_ADMIN) &&
	    !acl_change_scoped(srv, req, m)) {
		rr_srvcl_complete(srv, req);
		goto cleanup;
	}

	rr_status_t st = rr_server_acl_change(srv, &m->change, &req->index);

	if (st == RR_ERR_DENIED) {
		rr_srvcl_redirect_group(&srv->cluster, m->request_id, req->reply);
		rr_srvcl_complete(srv, req);
		goto cleanup;
	}

	if (st == RR_OK && req->index == 0) {
		rr_net_acl_ok_t ok = {m->request_id, rr_server_acl_version(srv), 0};

		rr_net_acl_ok_encode(&ok, req->reply->body);
		req->reply->type = RR_NET_FRAME_ACL_OK;
		req->reply->len = RR_NET_ACL_OK_BYTES;
		rr_srvcl_complete(srv, req);
		goto cleanup;
	}

	if (st != RR_OK) {
		rr_srvcl_reply_status(srv, st, m->request_id, req->reply);
		rr_srvcl_complete(srv, req);
		goto cleanup;
	}

	req->request_id = m->request_id;
	rr_srvcl_pending_wait(srv, req);

cleanup:
	rr_free(m);
}

static void drop_reply(rr_net_client_reply_t *reply, uint32_t request_id, uint16_t flags,
                       uint64_t index, const rr_server_drop_impact_t *im)
{
	uint16_t all = (uint16_t) (flags | (im->not_hosted ? RR_NET_DROP_NOT_HOSTED : 0u));
	rr_net_topic_drop_ok_t ok = {.request_id = request_id,
	                             .flags = all,
	                             .index = index,
	                             .topic_id = im->topic_id,
	                             .partitions = im->partitions,
	                             .messages = im->messages,
	                             .bytes = im->bytes,
	                             .acl_rules = im->acl_rules,
	                             .consumers = im->subscriptions,
	                             .cursors = im->cursors,
	                             .staged_txns = im->staged_txns,
	                             .prepared_txns = im->prepared_txns,
	                             .group_bytes = im->group_bytes};
	size_t len = 0;

	snprintf(ok.group, sizeof(ok.group), "%s", im->group);
	rr_net_topic_drop_ok_encode(&ok, reply->body, &len);
	reply->type = RR_NET_FRAME_TOPIC_DROP_OK;
	reply->len = (uint32_t) len;
}

/* An unknown topic is UNKNOWN_TOPIC here, not the code for a missing ACL rule. */
static void drop_status(struct rr_server *srv, rr_status_t st, uint32_t request_id,
                        rr_net_client_reply_t *reply)
{
	if (st == RR_ERR_NOT_FOUND) {
		rr_srvcl_set_error(reply, request_id, RR_NET_ERR_UNKNOWN_TOPIC);
	} else if (st == RR_ERR_DENIED) {
		rr_srvcl_redirect_group(&srv->cluster, request_id, reply);
	} else {
		rr_srvcl_reply_status(srv, st, request_id, reply);
	}
}

/*
 * Raft thread. A dry run counts what only the leader of the topic's group knows. True when this
 * node answered with a REDIRECT or BUSY: the group is not run here, not open here, or led
 * elsewhere. An unknown topic goes to the default group, so a redirect does not show which topics
 * exist.
 */
static bool dry_run_routed(struct rr_server *srv, const char *name, uint32_t request_id,
                           rr_net_client_reply_t *reply)
{
	const rr_apply_t *cl = srv->cluster.replay.apply;
	uint32_t id = 0;
	uint32_t group_id = 0;
	uint64_t changed = 0;
	rr_server_group_t *g = rr_srvtopic_group_named(srv, name, &id);

	if (g == NULL && rr_apply_find_topic_name(cl, name, &id) == RR_OK &&
	    rr_apply_topic_group(cl, id, &group_id) == RR_OK) {
		g = rr_server_group_find_data(srv, group_id);

		if (g == NULL && rr_srvmember_place(srv, group_id, &changed) != NULL) {
			rr_srvcl_redirect_elsewhere(srv, group_id, request_id, reply);
			return true;
		}

		if (g == NULL) {
			rr_srvcl_set_error(reply, request_id, RR_NET_ERR_BUSY);
			return true;
		}
	}

	if (g == NULL) {
		g = rr_server_group_find_data(srv, RR_GROUP_DEFAULT_ID);
	}

	if (g == NULL) {
		rr_srvcl_redirect_elsewhere(srv, RR_GROUP_DEFAULT_ID, request_id, reply);
		return true;
	}

	if (!rr_consensus_is_leader(g->consensus)) {
		rr_srvcl_redirect_group(g, request_id, reply);
		return true;
	}

	return false;
}

/*
 * Raft thread. A dry run answers at once. A drop waits in cl_pending like a create, and its answer
 * carries the counts that were measured just before the entry was proposed. A topic not known here
 * first waits for current cluster state. The leader of the topic's group also refuses here, before
 * the redirect to the cluster leader: only it knows the open transactions.
 */
static void handle_topic_drop(struct rr_server *srv, client_req_t *req)
{
	rr_net_topic_drop_t m;
	rr_status_t st;

	if (rr_net_topic_drop_decode(req->body, req->len, &m) != RR_OK) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_BAD_REQUEST);
		rr_srvcl_complete(srv, req);
		return;
	}

	bool dry = (m.flags & RR_NET_DROP_DRY_RUN) != 0;

	if (!dry && change_busy(srv, req)) {
		return;
	}

	/* Check the right first, so a client cannot find out which topics exist. */
	if (!rr_server_authorize(srv, req->principal, m.name, RR_ACL_ADMIN)) {
		RR_LOG_WARN("a client was denied a topic drop: no ACL rule gives it admin on the topic");
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_DENIED);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (dry && dry_run_routed(srv, m.name, m.request_id, req->reply)) {
		rr_srvcl_complete(srv, req);
		return;
	}

	st = rr_server_topic_drop_impact(srv, m.name, &req->impact);

	if (st == RR_ERR_NOT_FOUND && rr_srvtwait_unknown(srv, req, m.request_id)) {
		return;
	}

	if (st == RR_OK && dry) {
		drop_reply(req->reply, m.request_id, RR_NET_DROP_DRY_RUN, 0, &req->impact);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (st == RR_OK && (m.flags & RR_NET_DROP_ABORT_TXNS) == 0 &&
	    (req->impact.staged_txns != 0 || req->impact.prepared_txns != 0)) {
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_CONFIRM_REQUIRED);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (st == RR_OK) {
		st = rr_server_topic_drop(srv, m.name, &req->index);
	}

	if (st != RR_OK) {
		drop_status(srv, st, m.request_id, req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	req->request_id = m.request_id;
	req->topic_id = req->impact.topic_id;
	memcpy(req->name, m.name, strlen(m.name) + 1u);
	rr_srvcl_pending_wait(srv, req);
}

/* Raft thread. The drop is applied: st is what the apply did with it. */
static void answer_drop(struct rr_server *srv, client_req_t *req, rr_status_t st)
{
	if (st == RR_OK) {
		drop_reply(req->reply, req->request_id, 0, req->index, &req->impact);
	} else {
		drop_status(srv, st, req->request_id, req->reply);
	}
}

_Static_assert(RR_NET_ALTER_RETENTION == RR_SERVER_ALTER_RETENTION &&
                   RR_NET_ALTER_MAX_MESSAGE == RR_SERVER_ALTER_MAX_MESSAGE &&
                   RR_NET_ALTER_SEGMENT == RR_SERVER_ALTER_SEGMENT,
               "the wire mask bits are the server mask bits");

static void alter_reply(rr_net_client_reply_t *reply, uint32_t request_id, uint16_t flags,
                        uint64_t index, uint32_t version, const rr_server_alter_impact_t *im)
{
	uint16_t all = (uint16_t) (flags | (im->not_hosted ? RR_NET_ALTER_NOT_HOSTED : 0u));
	rr_net_topic_alter_ok_t ok = {.request_id = request_id,
	                              .flags = all,
	                              .index = index,
	                              .topic_id = im->topic_id,
	                              .settings_version = version,
	                              .changed = im->changed,
	                              .reductions = im->reductions,
	                              .old_retention_ms = im->old_retention_ms,
	                              .new_retention_ms = im->new_retention_ms,
	                              .old_max_message_bytes = im->old_max_message_bytes,
	                              .new_max_message_bytes = im->new_max_message_bytes,
	                              .old_segment_bytes = im->old_segment_bytes,
	                              .new_segment_bytes = im->new_segment_bytes,
	                              .detach_files = im->detach_files,
	                              .detach_bytes = im->detach_bytes,
	                              .detach_messages = im->detach_messages};

	rr_net_topic_alter_ok_encode(&ok, reply->body);
	reply->type = RR_NET_FRAME_TOPIC_ALTER_OK;
	reply->len = RR_NET_TOPIC_ALTER_OK_BYTES;
}

static void alter_status(struct rr_server *srv, rr_status_t st, uint32_t request_id,
                         rr_net_client_reply_t *reply)
{
	if (st == RR_ERR_NOT_FOUND) {
		rr_srvcl_set_error(reply, request_id, RR_NET_ERR_UNKNOWN_TOPIC);
	} else if (st == RR_ERR_CONFLICT) {
		rr_srvcl_set_error(reply, request_id, RR_NET_ERR_TOPIC_VERSION);
	} else if (st == RR_ERR_CONFIRM) {
		rr_srvcl_set_error(reply, request_id, RR_NET_ERR_CONFIRM_REQUIRED);
	} else {
		rr_srvcl_reply_status(srv, st, request_id, reply);
	}
}

/*
 * Raft thread. A dry run, and a change that alters nothing, answer at once. A change waits in
 * cl_pending like a create. A topic not known here first waits for current cluster state.
 */
static void handle_topic_alter(struct rr_server *srv, client_req_t *req)
{
	rr_net_topic_alter_t m;
	rr_server_alter_spec_t spec = {0};

	if (rr_net_topic_alter_decode(req->body, req->len, &m) != RR_OK) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_BAD_REQUEST);
		rr_srvcl_complete(srv, req);
		return;
	}

	bool dry = (m.flags & RR_NET_ALTER_DRY_RUN) != 0;

	if (!dry && change_busy(srv, req)) {
		return;
	}

	/* Check the right first, so a client cannot find out which topics exist. */
	if (!rr_server_authorize(srv, req->principal, m.name, RR_ACL_ADMIN)) {
		RR_LOG_WARN("a client was denied a topic alter: no ACL rule gives it admin on the topic");
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_DENIED);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (dry && dry_run_routed(srv, m.name, m.request_id, req->reply)) {
		rr_srvcl_complete(srv, req);
		return;
	}

	spec.name = m.name;
	spec.mask = m.mask;
	spec.expected_version = m.expected_version;
	spec.retention_ms = m.retention_ms;
	spec.max_message_bytes = m.max_message_bytes;
	spec.segment_bytes = m.segment_bytes;
	spec.confirm_reduction = (m.flags & RR_NET_ALTER_CONFIRM_REDUCTION) != 0;

	rr_status_t st = rr_server_topic_alter_impact(srv, &spec, &req->alter_impact);

	if (st == RR_ERR_NOT_FOUND && rr_srvtwait_unknown(srv, req, m.request_id)) {
		return;
	}

	if (st == RR_OK && dry) {
		alter_reply(req->reply, m.request_id, RR_NET_ALTER_DRY_RUN, 0,
		            req->alter_impact.settings_version, &req->alter_impact);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (st == RR_OK) {
		st = rr_server_topic_alter(srv, &spec, &req->index);
	}

	if (st == RR_OK && req->index == 0) {
		alter_reply(req->reply, m.request_id, 0, 0, req->alter_impact.settings_version,
		            &req->alter_impact);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (st == RR_ERR_DENIED) {
		rr_srvcl_redirect_group(&srv->cluster, m.request_id, req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (st != RR_OK) {
		alter_status(srv, st, m.request_id, req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	req->request_id = m.request_id;
	req->topic_id = req->alter_impact.topic_id;
	rr_srvcl_pending_wait(srv, req);
}

/* Raft thread. The alter is applied: st is what the apply did with it. */
static void answer_alter(struct rr_server *srv, client_req_t *req, rr_status_t st)
{
	if (st == RR_OK) {
		alter_reply(req->reply, req->request_id, 0, req->index,
		            req->alter_impact.settings_version + 1u, &req->alter_impact);
	} else {
		alter_status(srv, st, req->request_id, req->reply);
	}
}

static void ext_reply(rr_net_client_reply_t *reply, uint32_t request_id, uint16_t flags,
                      uint64_t index, uint32_t version, const rr_server_ext_impact_t *im)
{
	rr_net_topic_ext_ok_t ok = {.request_id = request_id,
	                            .flags = flags,
	                            .index = index,
	                            .topic_id = im->topic_id,
	                            .ext_version = version,
	                            .added = im->added,
	                            .removed = im->removed,
	                            .enabled = im->count};

	rr_net_topic_ext_ok_encode(&ok, reply->body);
	reply->type = RR_NET_FRAME_TOPIC_EXT_OK;
	reply->len = RR_NET_TOPIC_EXT_OK_BYTES;
}

/* Raft thread. Same flow as handle_topic_alter, with the extension version. */
static void handle_topic_ext(struct rr_server *srv, client_req_t *req)
{
	rr_net_topic_ext_t m;
	rr_server_ext_spec_t spec = {0};

	if (rr_net_topic_ext_decode(req->body, req->len, &m) != RR_OK) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_BAD_REQUEST);
		rr_srvcl_complete(srv, req);
		return;
	}

	bool dry = (m.flags & RR_NET_EXT_DRY_RUN) != 0;

	if (!dry && change_busy(srv, req)) {
		return;
	}

	/* Check the right first, so a client cannot find out which topics exist. */
	if (!rr_server_authorize(srv, req->principal, m.name, RR_ACL_ADMIN)) {
		RR_LOG_WARN("a client was denied an extension change: no ACL rule gives it admin");
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_DENIED);
		rr_srvcl_complete(srv, req);
		return;
	}

	spec.name = m.name;
	spec.expected_version = m.expected_version;
	spec.force = (m.flags & RR_NET_EXT_FORCE) != 0;
	spec.enable_count = m.enable.count;
	spec.disable_count = m.disable.count;

	for (size_t i = 0; i < m.enable.count; i++) {
		spec.enable[i] = m.enable.name[i];
	}

	for (size_t i = 0; i < m.disable.count; i++) {
		spec.disable[i] = m.disable.name[i];
	}

	rr_status_t st = rr_server_topic_ext_impact(srv, &spec, &req->ext_impact);

	if (st == RR_OK && dry) {
		ext_reply(req->reply, m.request_id, RR_NET_EXT_DRY_RUN, 0, req->ext_impact.ext_version,
		          &req->ext_impact);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (st == RR_OK) {
		st = rr_server_topic_ext(srv, &spec, &req->index);
	}

	if (st == RR_OK && req->index == 0) {
		ext_reply(req->reply, m.request_id, 0, 0, req->ext_impact.ext_version, &req->ext_impact);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (st == RR_ERR_DENIED) {
		rr_srvcl_redirect_group(&srv->cluster, m.request_id, req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (st != RR_OK) {
		alter_status(srv, st, m.request_id, req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	req->request_id = m.request_id;
	req->topic_id = req->ext_impact.topic_id;
	rr_srvcl_pending_wait(srv, req);
}

/* Raft thread. The change is applied: st is what the apply did with it. */
static void answer_ext(struct rr_server *srv, client_req_t *req, rr_status_t st)
{
	if (st == RR_OK) {
		ext_reply(req->reply, req->request_id, 0, req->index, req->ext_impact.ext_version + 1u,
		          &req->ext_impact);
	} else {
		alter_status(srv, st, req->request_id, req->reply);
	}
}

/* A caller without full admin sees the rules that apply to it and the rules in its scope. */
static bool acl_visible(const rr_acl_rule_t *r, const char *principal, const char **scope,
                        size_t count)
{
	return rr_acl_pattern_match(r->principal, principal) ||
	       rr_srvacl_in_scope(scope, count, r->topic);
}

/* Raft thread. Read one rule of the applied table, filtered by principal when one is given. */
static void handle_acl_list(struct rr_server *srv, client_req_t *req)
{
	rr_net_acl_list_t m;
	rr_net_acl_rule_t r = {0};
	const char **scope = NULL;
	size_t scope_count = 0;
	size_t len = 0;

	if (rr_net_acl_list_decode(req->body, req->len, &m) != RR_OK) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_BAD_REQUEST);
		rr_srvcl_complete(srv, req);
		return;
	}

	const rr_acl_table_t *t = rr_apply_acl(srv->cluster.replay.apply);
	bool all = rr_server_authorize(srv, req->principal, "*", RR_ACL_ADMIN) != 0;

	if (!all && rr_srvacl_admin_scope(t, req->principal, &scope, &scope_count) != RR_OK) {
		RR_LOG_WARN("an ACL read failed: no memory for the admin scope of the caller");
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_BUSY);
		rr_srvcl_complete(srv, req);
		return;
	}

	const rr_acl_rule_t *rule = NULL;
	uint32_t total = 0;

	for (size_t i = 0; i < rr_acl_table_count(t); i++) {
		const rr_acl_rule_t *cand = rr_acl_table_rule(t, i);

		if ((m.principal[0] != '\0' && strcmp(cand->principal, m.principal) != 0) ||
		    (!all && !acl_visible(cand, req->principal, scope, scope_count))) {
			continue;
		}

		if (total == m.index) {
			rule = cand;
		}

		total++;
	}

	rr_free(scope);
	r.request_id = m.request_id;
	r.version = rr_acl_table_version(t);
	r.total = total;
	r.index = m.index;

	if (rule != NULL) {
		r.actions = rule->actions;
		memcpy(r.principal, rule->principal, sizeof(r.principal));
		memcpy(r.topic, rule->topic, sizeof(r.topic));
	}

	if (rr_net_acl_rule_encode(&r, req->reply->body, &len) == RR_OK) {
		req->reply->type = RR_NET_FRAME_ACL_RULE;
		req->reply->len = len;
	} else {
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_INTERNAL);
	}

	rr_srvcl_complete(srv, req);
}

/* True when a group has a topic that the cluster table, and so the rules, do not know yet. */
static bool topics_behind(const struct rr_server *srv, const char *pattern)
{
	uint32_t hwm = rr_apply_topic_id_hwm(srv->cluster.replay.apply);

	for (const rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		const rr_apply_t *a = g->replay.apply;

		/* The topics are in id order. */
		for (size_t i = rr_apply_topic_count(a); i > 0 && rr_apply_topic_id_at(a, i - 1) > hwm;
		     i--) {
			rr_topic_def_t def;

			if (rr_apply_topic_def(a, rr_apply_topic_id_at(a, i - 1), &def) == RR_OK &&
			    (pattern[0] == '\0' || rr_acl_pattern_match(pattern, def.name))) {
				return true;
			}
		}
	}

	return false;
}

static const char *group_name(const rr_apply_t *cl, uint32_t group_id)
{
	const rr_meta_group_t *row = rr_apply_group_row(cl, group_id);

	return row != NULL ? row->name : "";
}

/* Raft thread. One topic of the applied state that the principal may see, in topic id order. */
static void handle_topic_list(struct rr_server *srv, client_req_t *req)
{
	rr_net_topic_list_t m;
	rr_net_topic_info_t r = {0};
	size_t len = 0;

	if (rr_net_topic_list_decode(req->body, req->len, &m) != RR_OK) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_BAD_REQUEST);
		rr_srvcl_complete(srv, req);
		return;
	}

	const rr_apply_t *a = NULL;
	const rr_apply_t *cl = srv->cluster.replay.apply;
	uint32_t total = 0;
	rr_topic_def_t found;
	bool have = false;
	bool behind = topics_behind(srv, m.pattern);

	for (size_t i = 0; i < rr_apply_topic_count(cl); i++) {
		uint32_t id = rr_apply_topic_id_at(cl, i);
		const rr_apply_t *group = NULL;
		rr_topic_def_t def;

		if (!topic_def(srv, id, &def, &group) ||
		    (m.pattern[0] != '\0' && !rr_acl_pattern_match(m.pattern, def.name)) ||
		    !rr_server_topic_visible(srv, req->principal, def.name)) {
			continue;
		}

		if (total == m.index) {
			a = group;
			found = def;
			have = true;
		}

		total++;
	}

	if (behind) {
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_BUSY);
		rr_srvcl_complete(srv, req);
		return;
	}

	r.request_id = m.request_id;
	r.total = total;
	r.index = m.index;

	if (have) {
		const _Atomic uint64_t *next = a != NULL ? rr_apply_topic_visible(a, found.topic_id) : NULL;
		const _Atomic uint64_t *first = a != NULL ? rr_apply_topic_first(a, found.topic_id) : NULL;
		uint64_t n = next != NULL ? atomic_load_explicit(next, memory_order_acquire) : 0;
		uint64_t f = first != NULL ? atomic_load_explicit(first, memory_order_acquire) : 0;

		r.topic_id = found.topic_id;
		r.partition_count = found.partition_count;
		r.max_message_bytes = found.max_message_bytes;
		r.segment_bytes = found.segment_bytes;
		r.retention_ms = found.retention_ms;
		r.messages = n > f ? n - f : 0;
		r.encrypted = found.encrypted;
		r.settings_version = found.settings_version;
		r.ext_version = found.ext_version;
		snprintf(r.name, sizeof(r.name), "%s", found.name);
		snprintf(r.group, sizeof(r.group), "%s", group_name(cl, found.group_id));
		r.exts.count = (uint8_t) found.ext_count;

		for (uint32_t i = 0; i < found.ext_count; i++) {
			snprintf(r.exts.name[i], sizeof(r.exts.name[i]), "%s", found.exts[i].name);
		}
	}

	if (rr_net_topic_info_encode(&r, req->reply->body, &len) == RR_OK) {
		req->reply->type = RR_NET_FRAME_TOPIC_INFO;
		req->reply->len = len;
	} else {
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_INTERNAL);
	}

	rr_srvcl_complete(srv, req);
}

/* A forming node has no group: it takes the founding frames and the admit and close steps only. */
static bool forming_allows(uint8_t type)
{
	return type == RR_NET_FRAME_FOUND_PREPARE || type == RR_NET_FRAME_FOUND_COMMIT ||
	       type == RR_NET_FRAME_FOUND_ABORT || type == RR_SRVCL_ADMIT || type == RR_SRVCL_CLOSE;
}

/* A node that drains before it stops takes what ends work, never new work. */
static bool draining_allows(uint8_t type)
{
	return type == RR_NET_FRAME_HEALTH || type == RR_NET_FRAME_ACK || type == RR_SRVCL_CLOSE ||
	       type == RR_SRVCL_ADMIT || type == RR_SRVCL_EXT_BLOB;
}

/* ACK has no reply; ADMIT, CLOSE and the extension calls are not client frames. */
static bool held_out_allows(uint8_t type)
{
	return type == RR_NET_FRAME_HEALTH || type == RR_NET_FRAME_ACK || type == RR_SRVCL_CLOSE ||
	       type >= RR_SRVCL_ADMIT;
}

static void dispatch(struct rr_server *srv, client_req_t *req)
{
	if (srv->twait_head != NULL && rr_srvtwait_follow(srv, req)) {
		return;
	}

	if (srv->forming && !forming_allows(req->type)) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   srv->found_exit_us != 0 ? RR_NET_ERR_FOUNDED : RR_NET_ERR_FORMING);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (atomic_load(&srv->stopping) && !draining_allows(req->type)) {
		if (req->type == RR_SRVCL_EXT_PROPOSE) {
			req->propose->status = RR_EXT_PROPOSE_STOPPING;
		} else if (req->type == RR_SRVCL_EXT_FILE) {
			req->propose->status = RR_EXT_FILE_STOPPING;
		}

		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_STOPPING);
		rr_srvcl_complete(srv, req);
		return;
	}

	/* A held-out cluster copy has no topic or ACL table: any other answer would be a guess. */
	if (srv->cluster.held_out && !held_out_allows(req->type)) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_NO_LEADER);
		rr_srvcl_complete(srv, req);
		return;
	}

	switch (req->type) {
		case RR_NET_FRAME_FOUND_PREPARE:
		case RR_NET_FRAME_FOUND_COMMIT:
		case RR_NET_FRAME_FOUND_ABORT:
			rr_srvfound_handle(srv, req);
			break;
		case RR_NET_FRAME_TOPIC_CREATE:
			handle_topic_create(srv, req);
			break;
		case RR_NET_FRAME_ACL_CHANGE:
			handle_acl_change(srv, req);
			break;
		case RR_NET_FRAME_ACL_LIST:
			handle_acl_list(srv, req);
			break;
		case RR_NET_FRAME_TOPIC_LIST:
			handle_topic_list(srv, req);
			break;
		case RR_NET_FRAME_TOPIC_DROP:
			handle_topic_drop(srv, req);
			break;
		case RR_NET_FRAME_TOPIC_ALTER:
			handle_topic_alter(srv, req);
			break;
		case RR_NET_FRAME_TOPIC_EXT:
			handle_topic_ext(srv, req);
			break;
		case RR_NET_FRAME_EXT_COMMAND:
			rr_srvextcmd_check(srv, req);
			break;
		case RR_NET_FRAME_HEALTH:
			rr_srvhealth_handle(srv, req);
			break;
		case RR_NET_FRAME_SAMPLE:
			rr_srvsample_check(srv, req);
			break;
		case RR_SRVCL_ADMIT:
			if (rr_server_authorize(srv, req->principal, "*", RR_ACL_ADMIN)) {
				req->cls = RR_NET_CLASS_ADMIN;
			} else if (rr_server_authorize(srv, req->principal, "*", RR_ACL_MONITOR)) {
				req->cls = RR_NET_CLASS_MONITOR;
			}

			req->admitted = req->cls != RR_NET_CLASS_NORMAL;
			rr_srvcl_complete(srv, req);
			break;
		case RR_NET_FRAME_NODE_LIST:
			rr_srvhealth_node_list(srv, req);
			break;
		case RR_NET_FRAME_GROUP_LIST:
			rr_srvgrouplist_handle(srv, req);
			break;
		case RR_NET_FRAME_MEMBER_ADD:
		case RR_NET_FRAME_MEMBER_PROMOTE:
		case RR_NET_FRAME_MEMBER_REMOVE:
			rr_srvmember_handle(srv, req);
			break;
		case RR_NET_FRAME_LEADER_TRANSFER:
			rr_srvleader_handle(srv, req);
			break;
		case RR_NET_FRAME_SETTING_SET:
			rr_srvsetting_handle(srv, req);
			break;
		case RR_SRVCL_EXT_PROPOSE:
			rr_srvextcmd_propose(srv, req);
			break;
		case RR_SRVCL_EXT_BLOB:
			rr_srvextcmd_blob(srv, req);
			break;
		case RR_SRVCL_EXT_FILE:
			rr_srvextfile_propose(srv, req);
			break;
		case RR_NET_FRAME_SUBSCRIBE:
			rr_srvsub_subscribe(srv, req);
			break;
		case RR_NET_FRAME_ACK:
			rr_srvsub_ack(srv, req);
			break;
		case RR_NET_FRAME_SEEK:
			rr_srvsub_seek(srv, req);
			break;
		case RR_SRVCL_CLOSE:
			rr_srvsub_close_session(srv, req->session_id);
			rr_srvtxn_handle(srv, req);
			break;
		case RR_NET_FRAME_BEGIN:
		case RR_NET_FRAME_PUBLISH:
		case RR_NET_FRAME_COMMIT:
		case RR_NET_FRAME_ROLLBACK:
		case RR_NET_FRAME_PREPARE:
			rr_srvtxn_handle(srv, req);
			break;
		default:
			rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
			                   RR_NET_ERR_BAD_REQUEST);
			rr_srvcl_complete(srv, req);
			break;
	}
}

void rr_srvcl_dispatch(struct rr_server *srv, client_req_t *req)
{
	dispatch(srv, req);
}

void rr_server_clients_pump(struct rr_server *srv)
{
	client_req_t *list = NULL;

	if (!srv->cl_ready) {
		return;
	}

	if (rr_mutex_lock(&srv->cl_mu) == RR_OK) {
		list = srv->cl_head;
		srv->cl_head = NULL;
		srv->cl_tail = NULL;
		srv->cl_queued = 0;

		rr_status_t st = rr_mutex_unlock(&srv->cl_mu);

		RR_UNUSED(st);
	}

	while (list != NULL) {
		client_req_t *req = list;

		/* Read the link first: the connection owns the request again once it is answered. */
		list = req->next;
		dispatch(srv, req);
	}

	check_pending(srv);
	rr_srvtxn_tick(srv);
}

/* Queue the request for the Raft thread. False when it was not queued: the reply holds the error.
 */
static bool enqueue(struct rr_server *srv, client_req_t *req, uint32_t rid)
{
	if (rr_mutex_lock(&srv->cl_mu) != RR_OK) {
		rr_srvcl_set_error(req->reply, rid, RR_NET_ERR_INTERNAL);
		return false;
	}

	if (srv->cl_closing || srv->cl_queued >= atomic_load(&srv->cl_max)) {
		rr_srvcl_set_error(req->reply, rid,
		                   srv->cl_closing ? RR_NET_ERR_STOPPING : RR_NET_ERR_BUSY);

		rr_status_t st = rr_mutex_unlock(&srv->cl_mu);

		RR_UNUSED(st);
		return false;
	}

	if (srv->cl_tail != NULL) {
		srv->cl_tail->next = req;
	} else {
		srv->cl_head = req;
	}

	srv->cl_tail = req;
	srv->cl_queued++;

	rr_status_t st = rr_mutex_unlock(&srv->cl_mu);

	RR_UNUSED(st);
	rr_server_wake(srv);
	return true;
}

/*
 * Queue the request and block until the Raft thread has answered it. True when it was answered;
 * false with the error in the reply when it was not queued.
 */
static bool submit_wait(struct rr_server *srv, client_req_t *req, uint32_t rid)
{
	rr_srvcl_waiter_t w = {.done = false};

	if (rr_mutex_init(&w.mu) != RR_OK) {
		rr_srvcl_set_error(req->reply, rid, RR_NET_ERR_INTERNAL);
		return false;
	}

	if (rr_cond_init(&w.cv) != RR_OK) {
		rr_mutex_destroy(&w.mu);
		rr_srvcl_set_error(req->reply, rid, RR_NET_ERR_INTERNAL);
		return false;
	}

	req->net = NULL;
	req->waiter = &w;

	bool queued = enqueue(srv, req, rid);
	rr_status_t st = queued ? rr_mutex_lock(&w.mu) : RR_OK;

	if (queued && st == RR_OK) {
		while (!w.done && st == RR_OK) {
			st = rr_cond_wait(&w.cv, &w.mu);
		}

		rr_status_t un = rr_mutex_unlock(&w.mu);

		st = st != RR_OK ? st : un;
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("a thread cannot wait for its client request: the lock failed, status %d",
		             (int) st);
	}

	req->waiter = NULL;
	rr_cond_destroy(&w.cv);
	rr_mutex_destroy(&w.mu);
	return queued && st == RR_OK;
}

void rr_srvcl_submit(struct rr_server *srv, client_req_t *req, uint32_t rid)
{
	bool answered = submit_wait(srv, req, rid);

	RR_UNUSED(answered);
}

/*
 * Worker thread. A SEEK with kind TIME becomes a SEEK with kind SEQUENCE (the first message at or
 * after the time) or LATEST (none yet), written to out. True when the body was a TIME seek. A scan
 * that fails fills the reply with an error.
 */
static bool resolve_seek_time(struct rr_server *srv, uint64_t session_id, const uint8_t *body,
                              size_t len, uint8_t out[RR_NET_SEEK_BYTES],
                              rr_net_client_reply_t *reply)
{
	rr_net_seek_t m;
	uint64_t seq = 0;

	if (rr_net_seek_decode(body, len, &m) != RR_OK || m.kind != RR_NET_SEEK_TIME) {
		return false;
	}

	rr_delivery_t *d = rr_srvsub_hold(srv, session_id, m.subscription_id);

	if (d == NULL) {
		return false;
	}

	rr_status_t st = rr_delivery_find_time(d, m.value, &seq);
	uint64_t first = rr_delivery_first(d);

	rr_delivery_release(d);

	/* The oldest file can still hold messages that retention has cut: start at the first left. */
	seq = seq != 0 && seq < first ? first : seq;

	if (st != RR_OK) {
		rr_srvcl_set_error(reply, m.request_id, RR_NET_ERR_INTERNAL);
		return true;
	}

	m.kind = seq == 0 ? RR_NET_SEEK_LATEST : RR_NET_SEEK_SEQUENCE;
	m.value = seq;
	rr_net_seek_encode(&m, out);
	return true;
}

static int client_handle(void *ctx, uint64_t session_id, const char *principal,
                         rr_net_client_req_t *net)
{
	client_req_t *req = net->server;
	const uint8_t *body = net->body;
	uint8_t type = net->type;
	rr_net_client_reply_t *reply = &net->reply;

	memset(req, 0, sizeof(*req));

	/* A stuck Raft thread cannot answer: do not queue behind it. */
	if (net->kind == RR_NET_CLIENT_REQ_FRAME && type == RR_NET_FRAME_HEALTH &&
	    rr_srvhealth_stale(ctx)) {
		rr_srvcl_set_error(reply, rr_srvcl_request_id(body, net->len), RR_NET_ERR_BUSY);
		return RR_NET_CLIENT_DONE;
	}

	if (net->kind == RR_NET_CLIENT_REQ_ADMIT) {
		type = RR_SRVCL_ADMIT;
	} else if (net->kind == RR_NET_CLIENT_REQ_CLOSED) {
		type = RR_SRVCL_CLOSE;
	}

	req->principal = principal;
	req->session_id = session_id;
	req->type = type;
	req->body = body;
	req->len = net->len;
	req->reply = reply;
	req->net = net;

	rr_net_seek_t seek;

	/* A SEEK by time scans the topic files: a worker does it, then queues the seek it found. */
	if (type == RR_NET_FRAME_SEEK && rr_net_seek_decode(body, net->len, &seek) == RR_OK &&
	    seek.kind == RR_NET_SEEK_TIME) {
		rr_srvwork_post(ctx, req);
		return RR_NET_CLIENT_PENDING;
	}

	return enqueue(ctx, req, rr_srvcl_request_id(body, net->len)) ? RR_NET_CLIENT_PENDING
	                                                              : RR_NET_CLIENT_DONE;
}

void rr_srvcl_work(struct rr_server *srv, client_req_t *req)
{
	if (req->ext_run) {
		rr_srvextcmd_run(srv, req);
	} else if (req->sample_run) {
		rr_srvsample_run(srv, req);
	} else if (resolve_seek_time(srv, req->session_id, req->body, req->len, req->seek,
	                             req->reply)) {
		if (req->reply->type == 0) {
			req->body = req->seek;
		}
	}

	if (req->type == RR_NET_FRAME_SEEK && req->reply->type == 0 &&
	    enqueue(srv, req, rr_srvcl_request_id(req->body, req->len))) {
		return;
	}

	rr_net_client_complete(req->net);
}

/*
 * Loop thread. The requests that pipeline: an allowlist, so a new frame type is taken alone until
 * someone decides otherwise. A change to the cluster tables, a SEEK and a SUBSCRIBE are taken
 * alone.
 */
static bool pipelines(uint8_t type)
{
	switch (type) {
		case RR_NET_FRAME_BEGIN:
		case RR_NET_FRAME_PUBLISH:
		case RR_NET_FRAME_COMMIT:
		case RR_NET_FRAME_ROLLBACK:
		case RR_NET_FRAME_PREPARE:
		case RR_NET_FRAME_ACK:
		case RR_NET_FRAME_HEALTH:
		case RR_NET_FRAME_TOPIC_LIST:
		case RR_NET_FRAME_ACL_LIST:
		case RR_NET_FRAME_NODE_LIST:
		case RR_NET_FRAME_GROUP_LIST:
		case RR_NET_FRAME_SAMPLE:
			return true;
		default:
			return false;
	}
}

/* Loop thread: the next frame of a subscription, or false when it has none now. */
static bool feed_next(void *ctx, void *feed, const uint8_t **frame, size_t *len)
{
	RR_UNUSED(ctx);
	return rr_delivery_next(feed, frame, len);
}

static void feed_release(void *ctx, void *feed)
{
	RR_UNUSED(ctx);
	rr_delivery_release(feed);
}

static bool feed_over(void *ctx, void *feed)
{
	RR_UNUSED(ctx);
	return rr_delivery_over(feed);
}

_Static_assert(RR_CLIENT_MAX_IN_FLIGHT_MAX == RR_NET_CLIENT_IN_FLIGHT_MAX,
               "client_max_in_flight fits what a SERVER_HELLO announces");

uint32_t rr_srvcl_queue_max(const rr_global_config_t *g)
{
	/* The most in flight, not the current value: a connection keeps the value of its hello. */
	return (g->max_connections + g->reserved_monitor_connections + g->reserved_admin_connections) *
	       RR_CLIENT_MAX_IN_FLIGHT_MAX;
}

uint64_t rr_srvcl_large_memory(const rr_global_config_t *g)
{
	uint64_t share = g->memory_total_bytes / 10u;

	if (g->client_large_publish_memory != 0) {
		return g->client_large_publish_memory;
	}

	return share > RR_CLIENT_LARGE_MEMORY_MIN ? share : RR_CLIENT_LARGE_MEMORY_MIN;
}

bool rr_srvcl_memory_fits(const rr_global_config_t *g, uint32_t in_flight)
{
	uint64_t places = (uint64_t) g->max_connections + g->reserved_monitor_connections +
	                  g->reserved_admin_connections;
	uint64_t slot = rr_net_client_slot_bytes(sizeof(client_req_t));
	uint64_t small = places * (in_flight - 1u) * (slot + g->client_large_publish_threshold);
	uint64_t large = rr_srvcl_large_memory(g);
	uint64_t room = g->memory_total_bytes > g->extension_pool_bytes
	                    ? g->memory_total_bytes - g->extension_pool_bytes
	                    : 0;

	/* With no resolved total (a node not started by rrd) there is nothing to check against. */
	if (g->memory_total_bytes == 0 || small + large <= room) {
		return true;
	}

	RR_LOG_ERROR("client requests in flight may hold more than the memory: %llu connections x "
	             "(client_max_in_flight = %u - 1) x (%llu + client_large_publish_threshold = %u) + "
	             "client_large_publish_memory = %llu bytes is above max_allocated_memory = %llu "
	             "minus max_extension_memory = %llu bytes",
	             (unsigned long long) places, (unsigned) in_flight, (unsigned long long) slot,
	             (unsigned) g->client_large_publish_threshold, (unsigned long long) large,
	             (unsigned long long) g->memory_total_bytes,
	             (unsigned long long) g->extension_pool_bytes);
	return false;
}

rr_status_t rr_server_clients_init(struct rr_server *srv)
{
	if (!rr_srvcl_memory_fits(&srv->cfg.global, srv->cfg.global.client_max_in_flight)) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_mutex_init(&srv->cl_mu);

	if (st != RR_OK) {
		return st;
	}

	srv->cl_cap = srv->cfg.global.max_connections;
	srv->cl_cap_monitor = srv->cfg.global.reserved_monitor_connections;
	srv->cl_cap_admin = srv->cfg.global.reserved_admin_connections;
	atomic_store(&srv->cl_max, rr_srvcl_queue_max(&srv->cfg.global));
	srv->cl_ready = true;
	return RR_OK;
}

void rr_server_clients_hooks(struct rr_server *srv, rr_net_client_hooks_t *out)
{
	out->handle = client_handle;
	out->asks = RR_NET_CLIENT_ASK_ADMIT | RR_NET_CLIENT_ASK_CLOSED;
	out->reserved_monitor = srv->cfg.global.reserved_monitor_connections;
	out->reserved_admin = srv->cfg.global.reserved_admin_connections;
	out->restricted = !srv->cfg.global.accept_clients;
	out->feed_next = feed_next;
	out->feed_release = feed_release;
	out->feed_over = feed_over;
	out->pipelines = pipelines;
	out->max_connections = srv->cfg.global.max_connections;
	out->keepalive_ms = srv->cfg.global.client_keepalive_ms;
	out->max_message_bytes = RR_MESSAGE_HARD_MAX_BYTES;
	out->txn_max_bytes = (uint32_t) srv->cfg.global.txn_max_bytes;
	out->txn_max_messages = srv->cfg.global.txn_max_messages;
	out->txn_timeout_ms = srv->cfg.global.txn_timeout_ms;
	out->max_in_flight = srv->cfg.global.client_max_in_flight;
	out->large_threshold = srv->cfg.global.client_large_publish_threshold;
	out->large_memory = rr_srvcl_large_memory(&srv->cfg.global);
	out->req_bytes = sizeof(client_req_t);
	out->threads = srv->cfg.global.network_threads;
	out->send_buffer_bytes = srv->cfg.global.client_send_buffer_bytes;
	out->send_stall_ms = srv->cfg.global.client_send_stall_ms;
	out->ctx = srv;
}

/*
 * Answer every waiting request, so the connections can end before the network stops: one not
 * taken gets BUSY, one whose entry may commit ends its connection with no reply.
 */
void rr_server_clients_close(struct rr_server *srv)
{
	client_req_t *list = NULL;

	if (!srv->cl_ready || rr_mutex_lock(&srv->cl_mu) != RR_OK) {
		return;
	}

	srv->cl_closing = true;
	list = srv->cl_head;
	srv->cl_head = NULL;
	srv->cl_tail = NULL;
	srv->cl_queued = 0;

	rr_status_t st = rr_mutex_unlock(&srv->cl_mu);

	RR_UNUSED(st);

	if (srv->cl_pending != NULL) {
		client_req_t *pending = srv->cl_pending;

		srv->cl_pending = NULL;

		/* A SUBSCRIBE start or SEEK sets an absolute place: BUSY, a repeat is safe. */
		if (pending->type == RR_NET_FRAME_SUBSCRIBE || pending->type == RR_NET_FRAME_SEEK) {
			rr_srvcl_set_error(pending->reply, pending->request_id, RR_NET_ERR_BUSY);
		} else {
			pending_unknown(pending);
		}

		rr_srvcl_complete(srv, pending);
	}

	rr_srvtxn_close(srv);
	rr_srvsub_close_all(srv);
	rr_srvtwait_close(srv);

	while (list != NULL) {
		client_req_t *req = list;

		list = req->next;
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_STOPPING);
		rr_srvcl_complete(srv, req);
	}

	/* After the queue: a handler that waits for the Raft thread got its answer and can end. */
	rr_srvwork_stop(srv);
}

void rr_server_clients_destroy(struct rr_server *srv)
{
	rr_srvwork_destroy(srv);

	if (srv->cl_ready) {
		rr_mutex_destroy(&srv->cl_mu);
		srv->cl_ready = false;
	}
}
