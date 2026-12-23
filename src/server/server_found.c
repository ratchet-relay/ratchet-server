/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/crypto/node_id.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/protocol.h"
#include "ratchet/server/server.h"
#include "ratchet/storage/metafile.h"
#include "server_client_internal.h"
#include "server_clock_internal.h"
#include "server_state_internal.h"

/* After FOUND_OK the reply must reach the tool before the node restarts. */
#define EXIT_GRACE_US 300000ull

void rr_srvfound_drop(struct rr_server *srv)
{
	rr_free(srv->found_hold);
	srv->found_hold = NULL;
}

static void reply_ok(client_req_t *req, uint32_t request_id)
{
	rr_net_found_id_encode(request_id, req->reply->body);
	req->reply->type = RR_NET_FRAME_FOUND_OK;
	req->reply->len = RR_NET_FOUND_ID_BYTES;
}

static bool is_self(const struct rr_server *srv, const rr_net_found_node_t *n)
{
	return n->port == srv->self_port && strcmp(n->host, srv->self_host) == 0;
}

/* Why the list is refused, or 0. It must name this node and give every node its own id. */
static int check_list(const struct rr_server *srv, const rr_net_found_prepare_t *m)
{
	bool self = false;
	int32_t ids[RR_NET_FOUND_NODES_MAX];

	for (size_t i = 0; i < m->count; i++) {
		self = self || is_self(srv, &m->nodes[i]);

		if (rr_crypto_node_id(m->nodes[i].host, m->nodes[i].port, &ids[i]) != RR_OK) {
			return RR_NET_ERR_BAD_REQUEST;
		}

		for (size_t j = 0; j < i; j++) {
			if (ids[j] == ids[i]) {
				return RR_NET_ERR_MEMBER_ID_CONFLICT;
			}
		}
	}

	return self ? 0 : RR_NET_ERR_SELF_NOT_IN_LIST;
}

/*
 * True when the node saved a member list as a learner and no leader ever reached it. The term is
 * synced before the first entry or snapshot of a leader is taken, so a crash does not hide one.
 */
static bool never_added(const struct rr_server *srv)
{
	const rr_meta_t *meta = &srv->cluster.replay.meta;
	uint32_t any = 0;
	uint32_t listed = 0;

	if (srv->forming || srv->cluster.held_out || srv->cluster.consensus == NULL ||
	    srv->cluster.vote.join_floor != 0 || rr_consensus_term(srv->cluster.consensus) != 0 ||
	    rr_consensus_last_index(srv->cluster.consensus) != 0) {
		return false;
	}

	/* A member that lost its cluster copy starts at term 0: its data group copies tell. */
	if (rr_server_group_first_copy(srv, &any, &listed) != RR_OK || any != 0) {
		return false;
	}

	for (size_t i = 0; i < meta->member_count; i++) {
		if (meta->members[i].id == srv->cfg.global.node_id) {
			return meta->members[i].voting == 0;
		}
	}

	return false;
}

/* True when the saved list and settings are those of m, in any order. m passed check_list. */
static bool holds_list(const struct rr_server *srv, const rr_net_found_prepare_t *m)
{
	const rr_meta_t *meta = &srv->cluster.replay.meta;
	rr_net_settings_t own;

	rr_server_settings_get(srv, &own);

	if (meta->member_count != m->count || own.max_frame_bytes != m->settings.max_frame_bytes ||
	    own.max_inflight_appends != m->settings.max_inflight_appends ||
	    own.min_voters != m->settings.min_voters || own.max_groups != m->settings.max_groups) {
		return false;
	}

	for (size_t i = 0; i < m->count; i++) {
		bool found = false;

		for (size_t j = 0; j < meta->member_count && !found; j++) {
			const rr_meta_member_t *s = &meta->members[j];

			found = s->port == m->nodes[i].port && strcmp(s->host, m->nodes[i].host) == 0 &&
			        (s->voting != 0) == (i < m->voters);
		}

		if (!found) {
			return false;
		}
	}

	return true;
}

static void do_prepare(struct rr_server *srv, client_req_t *req, uint32_t request_id)
{
	rr_net_found_prepare_t m;
	uint64_t now = 0;

	if (rr_net_found_prepare_decode(req->body, req->len, &m) != RR_OK ||
	    rr_srvclock_us(&now) != RR_OK) {
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_BAD_REQUEST);
		return;
	}

	int why = check_list(srv, &m);

	if (why != 0) {
		RR_LOG_WARN("a member list was refused (error %d, this node = %s:%u)", why, srv->self_host,
		            (unsigned) srv->self_port);
		rr_srvcl_set_error(req->reply, request_id, (uint16_t) why);
		return;
	}

	if (!srv->forming && !holds_list(srv, &m)) {
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_NOT_FORMING);
		return;
	}

	if (srv->found_hold == NULL) {
		srv->found_hold = RR_NEW(RR_MEM_MISC, rr_net_found_prepare_t);
	}

	if (srv->found_hold == NULL) {
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_INTERNAL);
		return;
	}

	*srv->found_hold = m;
	srv->found_digest = rr_net_found_digest(req->body, req->len);
	srv->found_deadline_us = now + srv->cfg.global.prepare_hold_timeout_ms * 1000ull;
	RR_LOG_INFO("holding a member list of %u nodes (prepare_hold_timeout = %llu ms)",
	            (unsigned) m.count, (unsigned long long) srv->cfg.global.prepare_hold_timeout_ms);
	reply_ok(req, request_id);
}

/* The held list and settings as saved: the first voters vote, the others stay non-voting. */
static rr_status_t save_list(struct rr_server *srv)
{
	const rr_net_found_prepare_t *h = srv->found_hold;
	rr_meta_t *meta = &srv->cluster.replay.meta;

	memset(meta->members, 0, sizeof(meta->members));
	meta->member_count = h->count;

	for (size_t i = 0; i < h->count; i++) {
		int32_t id = 0;
		rr_status_t st = rr_crypto_node_id(h->nodes[i].host, h->nodes[i].port, &id);

		if (st != RR_OK) {
			return st;
		}

		meta->members[i].id = (uint32_t) id;
		meta->members[i].voting = i < h->voters ? 1 : 0;
		meta->members[i].read_only = i < h->voters ? 0 : 1;
		meta->members[i].port = h->nodes[i].port;
		snprintf(meta->members[i].host, sizeof(meta->members[i].host), "%s", h->nodes[i].host);
	}

	rr_status_t st = rr_server_settings_store(srv, &h->settings);

	return st != RR_OK ? st : rr_meta_save(srv->cluster.dir, meta);
}

static void do_commit(struct rr_server *srv, client_req_t *req, uint32_t request_id)
{
	uint32_t id = 0;
	uint32_t digest = 0;
	uint64_t now = 0;

	if (rr_net_found_commit_decode(req->body, req->len, &id, &digest) != RR_OK) {
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_BAD_REQUEST);
		return;
	}

	/* A repeat of a commit that went through gets the same answer. */
	if (srv->found_exit_us != 0 && digest == srv->found_digest) {
		reply_ok(req, request_id);
		return;
	}

	if (srv->found_hold == NULL || digest != srv->found_digest || rr_srvclock_us(&now) != RR_OK) {
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_FOUND_MISMATCH);
		return;
	}

	if (!srv->forming) {
		RR_LOG_INFO("the member list of %u nodes is already saved, waiting to be added",
		            (unsigned) srv->found_hold->count);
		rr_srvfound_drop(srv);
		reply_ok(req, request_id);
		return;
	}

	rr_status_t st = save_list(srv);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot save the member list, status %d: this node stays forming", (int) st);
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_INTERNAL);
		return;
	}

	RR_LOG_INFO("founding: the member list of %u nodes is saved, restarting as a member",
	            (unsigned) srv->found_hold->count);
	rr_srvfound_drop(srv);
	srv->found_exit_us = now + EXIT_GRACE_US;
	reply_ok(req, request_id);
}

void rr_srvfound_handle(struct rr_server *srv, client_req_t *req)
{
	uint32_t request_id = rr_srvcl_request_id(req->body, req->len);

	if (!rr_server_authorize(srv, req->principal, "*", RR_ACL_ADMIN)) {
		RR_LOG_WARN("a client was denied a founding request: it needs admin on all topics");
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_DENIED);
	} else if ((!srv->forming && (req->type == RR_NET_FRAME_FOUND_ABORT || !never_added(srv))) ||
	           (srv->found_exit_us != 0 && req->type != RR_NET_FRAME_FOUND_COMMIT)) {
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_NOT_FORMING);
	} else if (req->type == RR_NET_FRAME_FOUND_PREPARE) {
		do_prepare(srv, req, request_id);
	} else if (req->type == RR_NET_FRAME_FOUND_COMMIT) {
		do_commit(srv, req, request_id);
	} else {
		rr_srvfound_drop(srv);
		reply_ok(req, request_id);
	}

	rr_srvcl_complete(srv, req);
}

void rr_srvfound_tick(struct rr_server *srv)
{
	uint64_t now = 0;

	if (srv->found_hold == NULL || rr_srvclock_us(&now) != RR_OK || now < srv->found_deadline_us) {
		return;
	}

	RR_LOG_WARN("the member list was dropped: no FOUND_COMMIT came in time "
	            "(prepare_hold_timeout = %llu ms)",
	            (unsigned long long) srv->cfg.global.prepare_hold_timeout_ms);
	rr_srvfound_drop(srv);
}
