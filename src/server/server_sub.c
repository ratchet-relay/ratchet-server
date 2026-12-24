/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/consensus/consensus.h"
#include "ratchet/core/limits.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/server/server.h"
#include "server_client_internal.h"
#include "server_clock_internal.h"

/* A SUBSCRIBE waits this many election timers for current state, then it is refused. */
#define SUB_WAIT_ELECTIONS 2ull

_Static_assert(RR_CONFIG_BATCH_MESSAGES_MAX == RR_NET_BATCH_COUNT_MAX,
               "batch_max_messages must match the protocol limit");

/* Wake the connections that read a feed of the group, and only those. */
static void wake_group(const rr_server_group_t *g)
{
	rr_net_peers_wake_clients(g->srv->net, g->id);
}

void rr_srvsub_wake(rr_server_group_t *g)
{
	uint64_t epoch = rr_apply_visible_epoch(g->replay.apply);

	if (epoch == g->feed_epoch) {
		return;
	}

	g->feed_epoch = epoch;
	wake_group(g);
}

static uint32_t clamp(uint32_t asked, uint32_t def, uint32_t max)
{
	uint32_t v = asked == 0 ? def : asked;

	return v > max ? max : v;
}

/* The Raft thread changes the list under the lock. It reads the list with no lock. */
static void list_lock(struct rr_server *srv)
{
	if (rr_mutex_lock(&srv->sub_mu) != RR_OK) {
		RR_LOG_ERROR("cannot lock the subscription list");
	}
}

static void list_unlock(struct rr_server *srv)
{
	if (rr_mutex_unlock(&srv->sub_mu) != RR_OK) {
		RR_LOG_ERROR("cannot unlock the subscription list");
	}
}

rr_status_t rr_srvsub_init(struct rr_server *srv)
{
	rr_status_t st = rr_mutex_init(&srv->sub_mu);

	srv->sub_mu_ready = st == RR_OK;
	return st;
}

void rr_srvsub_destroy(struct rr_server *srv)
{
	if (srv->sub_mu_ready) {
		rr_mutex_destroy(&srv->sub_mu);
		srv->sub_mu_ready = false;
	}
}

static const rr_sub_t *find_sub(const struct rr_server *srv, uint64_t session_id, uint32_t id)
{
	for (const rr_sub_t *s = srv->subs; s != NULL; s = s->next) {
		if (s->id == id && s->session_id == session_id) {
			return s;
		}
	}

	return NULL;
}

rr_delivery_t *rr_srvsub_hold(struct rr_server *srv, uint64_t session_id, uint32_t sub_id)
{
	rr_delivery_t *d = NULL;

	list_lock(srv);

	const rr_sub_t *s = find_sub(srv, session_id, sub_id);

	if (s != NULL) {
		d = s->delivery;
		rr_delivery_retain(d);
	}

	list_unlock(srv);
	return d;
}

static bool same_stream(const rr_sub_t *s, uint32_t topic_id, const char *name)
{
	return s->topic_id == topic_id && strcmp(s->name, name) == 0;
}

/* The highest sequence that this node sent to a closed subscription of the stream, in a generation.
 */
static uint64_t sent_before(const rr_server_group_t *g, uint32_t topic_id, const char *name,
                            uint32_t generation)
{
	const rr_cursor_t *row = rr_cursor_table_find(g->sub_hw, topic_id, name);

	return row != NULL && row->generation == generation ? row->value : 0;
}

/* Start delivery from the cursor that this node holds. Messages sent before are flagged. */
static void activate(const rr_sub_t *s)
{
	rr_server_group_t *g = s->group;
	uint32_t gen = 0;
	uint64_t cursor = 0;

	rr_srvcur_get(g, s->topic_id, s->name, 0, &gen, &cursor);
	rr_delivery_activate(s->delivery, gen, cursor, sent_before(g, s->topic_id, s->name, gen));
	wake_group(g);
}

/* Remember what this node sent, so a later owner here flags the messages as redelivered. */
static void remember_sent(const rr_sub_t *s)
{
	uint32_t gen = 0;
	uint64_t sent = rr_delivery_sent(s->delivery, &gen);

	if (sent > 0) {
		rr_status_t st = rr_cursor_table_update(s->group->sub_hw, s->topic_id, s->name, gen, sent);

		RR_UNUSED(st);
	}
}

/* True when the applied lease names this subscription as the owner of its stream. */
static bool owns_lease(const rr_sub_t *s)
{
	uint32_t node = 0;
	uint64_t session = 0;

	return rr_srvlease_owner(s->group, s->topic_id, s->name, &node, &session) != 0 &&
	       node == s->group->srv->cfg.global.node_id && session == s->session_id;
}

/* Start an active delivery again on a cursor. What it sent before comes again as redelivered. */
static void restart(const rr_sub_t *s, uint32_t gen, uint64_t value)
{
	uint32_t old_gen = 0;
	uint64_t sent = rr_delivery_sent(s->delivery, &old_gen);
	rr_status_t st = rr_cursor_table_update(s->group->cur_local, s->topic_id, s->name, gen, value);

	RR_UNUSED(st);
	rr_delivery_activate(s->delivery, gen, value, sent);
}

/* An applied SET that no request waits for moved the cursor of an owner: follow it. */
static void follow_set(const rr_sub_t *s)
{
	uint32_t old_gen = 0;
	uint32_t gen = 0;
	uint64_t value = 0;

	rr_delivery_sent(s->delivery, &old_gen);
	rr_srvcur_get(s->group, s->topic_id, s->name, 1, &gen, &value);

	if (gen <= old_gen) {
		return;
	}

	restart(s, gen, value);
	wake_group(s->group);
	RR_LOG_INFO("a delivery starts again: its cursor moved (topic_id = %u, generation %u to %u)",
	            (unsigned) s->topic_id, (unsigned) old_gen, (unsigned) gen);
}

void rr_srvsub_reconcile(rr_server_group_t *g)
{
	uint64_t epoch = rr_apply_lease_epoch(g->replay.apply);
	rr_status_t set_status = RR_OK;
	uint64_t set_index = rr_apply_cursor_result(g->replay.apply, &set_status);

	RR_UNUSED(set_status);

	if (!g->sub_reconcile && epoch == g->sub_lease_epoch && set_index == g->sub_set_index) {
		return;
	}

	g->sub_reconcile = false;
	g->sub_lease_epoch = epoch;
	g->sub_set_index = set_index;

	for (const rr_sub_t *s = g->srv->subs; s != NULL; s = s->next) {
		if (s->group != g) {
			continue;
		}

		bool active = rr_delivery_is_active(s->delivery);
		bool owner = !g->lease_fenced && owns_lease(s);

		if (owner && !active) {
			activate(s);
		} else if (!owner && active) {
			/* No wake: a feed that is not active has nothing to send. Activation wakes it. */
			remember_sent(s);
			rr_delivery_deactivate(s->delivery);
		} else if (owner) {
			follow_set(s);
		}
	}
}

static void free_sub(struct rr_server *srv, rr_sub_t **link)
{
	rr_sub_t *s = *link;

	list_lock(srv);
	*link = s->next;
	srv->sub_count--;
	list_unlock(srv);
	rr_delivery_release(s->delivery);
	rr_free(s->principal);
	rr_free(s);
}

static void unlink_sub(struct rr_server *srv, rr_sub_t **link)
{
	rr_sub_t *s = *link;

	if (rr_delivery_is_active(s->delivery)) {
		remember_sent(s);
	}

	/* The release flushes the cursor first, so the next owner starts at this ack. */
	rr_status_t st = rr_srvlease_release(s->group, s->topic_id, s->name, s->session_id);

	if (st != RR_OK) {
		RR_LOG_WARN("cannot release a lease, status %d (topic_id = %u)", (int) st,
		            (unsigned) s->topic_id);
	}

	free_sub(srv, link);
}

void rr_srvsub_close_session(struct rr_server *srv, uint64_t session_id)
{
	rr_sub_t **link = &srv->subs;

	while (*link != NULL) {
		if ((*link)->session_id == session_id) {
			unlink_sub(srv, link);
		} else {
			link = &(*link)->next;
		}
	}
}

size_t rr_srvsub_drop_topic(struct rr_server *srv, uint32_t topic_id)
{
	size_t ended = 0;
	rr_sub_t **link = &srv->subs;

	while (*link != NULL) {
		if ((*link)->topic_id == topic_id) {
			rr_delivery_end((*link)->delivery, RR_NET_ERR_TOPIC_DELETED);
			wake_group((*link)->group);
			unlink_sub(srv, link);
			ended++;
		} else {
			link = &(*link)->next;
		}
	}

	return ended;
}

/* A topic gone from the catalog is being dropped: the drop ends it with TOPIC_DELETED. */
static bool keeps_consume(struct rr_server *srv, const rr_sub_t *s)
{
	uint32_t id = 0;

	return rr_apply_find_topic_name(srv->cluster.replay.apply, s->topic, &id) != RR_OK ||
	       id != s->topic_id ||
	       rr_server_authorize(srv, s->principal, s->topic, RR_ACL_CONSUME) != 0;
}

void rr_srvsub_acl_check(struct rr_server *srv)
{
	uint64_t version = rr_server_acl_version(srv);

	if (version == srv->sub_acl_version) {
		return;
	}

	size_t ended = 0;
	rr_sub_t **link = &srv->subs;

	while (*link != NULL) {
		const rr_sub_t *s = *link;

		if (keeps_consume(srv, s)) {
			link = &(*link)->next;
			continue;
		}

		RR_LOG_DEBUG("a subscription ended: its client lost consume (session = %llu, "
		             "subscription = %u, topic_id = %u)",
		             (unsigned long long) s->session_id, (unsigned) s->id, (unsigned) s->topic_id);
		rr_delivery_end(s->delivery, RR_NET_ERR_DENIED);
		wake_group(s->group);
		unlink_sub(srv, link);
		ended++;
	}

	if (ended > 0) {
		RR_LOG_WARN("an ACL change ended %zu subscriptions: no rule gives their clients consume "
		            "(acl version = %llu)",
		            ended, (unsigned long long) version);
	}

	srv->sub_acl_version = version;
}

static void drop_waits(rr_server_group_t *g)
{
	while (g->sub_wait_head != NULL) {
		client_req_t *req = g->sub_wait_head;

		g->sub_wait_head = req->wait_next;
		rr_srvcl_set_error(req->reply, req->request_id, RR_NET_ERR_BUSY);
		rr_srvcl_complete(g->srv, req);
	}

	g->sub_wait_tail = NULL;
}

void rr_srvsub_pause_all(struct rr_server *srv)
{
	for (const rr_sub_t *s = srv->subs; s != NULL; s = s->next) {
		rr_delivery_pause(s->delivery);
	}
}

bool rr_srvsub_waiting(const struct rr_server *srv)
{
	for (const rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		if (g->sub_wait_head != NULL) {
			return true;
		}
	}

	for (const rr_sub_t *s = srv->subs; s != NULL; s = s->next) {
		if (rr_delivery_unacked(s->delivery)) {
			return true;
		}
	}

	return false;
}

void rr_srvsub_stop_all(struct rr_server *srv)
{
	for (const rr_sub_t *s = srv->subs; s != NULL; s = s->next) {
		rr_delivery_end(s->delivery, RR_NET_ERR_STOPPING);
		wake_group(s->group);
	}
}

bool rr_srvsub_ends_taken(const struct rr_server *srv)
{
	for (const rr_sub_t *s = srv->subs; s != NULL; s = s->next) {
		if (!rr_delivery_end_taken(s->delivery)) {
			return false;
		}
	}

	return true;
}

void rr_srvsub_close_all(struct rr_server *srv)
{
	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		drop_waits(g);
	}

	while (srv->subs != NULL) {
		free_sub(srv, &srv->subs);
	}
}

void rr_srvsub_close_group(rr_server_group_t *g)
{
	struct rr_server *srv = g->srv;
	client_req_t *req = srv->cl_pending;
	rr_sub_t **link = &srv->subs;

	/* A SEEK, or a SUBSCRIBE that moves its cursor, waits in cl_pending for a SET in the group. */
	if (req != NULL && (req->type == RR_NET_FRAME_SEEK || req->type == RR_NET_FRAME_SUBSCRIBE) &&
	    req->group == g) {
		srv->cl_pending = NULL;
		rr_srvcl_set_error(req->reply, req->request_id, RR_NET_ERR_BUSY);
		rr_srvcl_complete(srv, req);
	}

	drop_waits(g);

	while (*link != NULL) {
		if ((*link)->group == g) {
			rr_delivery_end((*link)->delivery, RR_NET_ERR_TOPIC_DELETED);
			free_sub(srv, link);
		} else {
			link = &(*link)->next;
		}
	}

	wake_group(g);
}

/* The first sequence that is left in the topic. */
static uint64_t first_left(const rr_server_group_t *g, uint32_t topic_id)
{
	const _Atomic uint64_t *first = rr_apply_topic_first(g->replay.apply, topic_id);

	return first == NULL ? 1u : atomic_load_explicit(first, memory_order_acquire);
}

/*
 * True when a consumer holds the stream: the lease names another node, or a session of this node
 * that still has its subscription. A lease that outlived its subscription here holds nothing.
 */
static bool stream_held(const rr_server_group_t *g, uint32_t topic_id, const char *name)
{
	uint32_t node = 0;
	uint64_t session = 0;

	if (rr_srvlease_owner(g, topic_id, name, &node, &session) == 0) {
		return false;
	}

	if (node != g->srv->cfg.global.node_id) {
		return true;
	}

	for (const rr_sub_t *s = g->srv->subs; s != NULL; s = s->next) {
		if (s->group == g && same_stream(s, topic_id, name) && s->session_id == session) {
			return true;
		}
	}

	return false;
}

/*
 * 0 when the subscription opens on the cursor as it is, else the error code; *target is then 0. A
 * usable cursor opens with any start. EARLIEST or LATEST on a name with no usable cursor (none, or
 * one behind retention) sets *target to the cursor they move to, but only when no consumer holds
 * the stream: else the cursor stays. A cursor of 0 has taken nothing: it is never behind.
 */
static uint16_t check_start(const rr_server_group_t *g, const rr_net_subscribe_t *m,
                            uint32_t topic_id, uint64_t *target)
{
	uint32_t gen = 0;
	uint64_t value = 0;
	uint64_t first = first_left(g, topic_id);
	uint32_t node = 0;
	uint64_t session = 0;

	*target = 0;
	rr_srvcur_get(g, topic_id, m->name, 0, &gen, &value);

	bool behind = value != 0 && value + 1u < first;
	uint16_t resume = behind ? RR_NET_ERR_CURSOR_BEHIND_RETENTION : 0;

	if (m->start == RR_NET_START_RESUME || (value != 0 && !behind) ||
	    (value == 0 && rr_srvlease_owner(g, topic_id, m->name, &node, &session) != 0)) {
		return resume;
	}

	/* An owner is ended on what it was sent, so its acked cursor can be behind retention. */
	if (behind && stream_held(g, topic_id, m->name)) {
		return 0;
	}

	if (m->start == RR_NET_START_EARLIEST) {
		*target = behind ? first - 1u : 0;
		return 0;
	}

	uint64_t next_seq = 0;

	if (rr_apply_topic_next_seq(g->replay.apply, topic_id, &next_seq) != RR_OK) {
		return RR_NET_ERR_BAD_REQUEST;
	}

	/* LATEST: the next message sent is the next one published. */
	*target = behind || next_seq > first ? next_seq - 1u : 0;
	return 0;
}

static void fail(struct rr_server *srv, client_req_t *req, uint32_t rid, uint16_t code)
{
	rr_srvcl_set_error(req->reply, rid, code);
	rr_srvcl_complete(srv, req);
}

/* Make the delivery of a subscription on a topic. Needs the config of the topic. */
static rr_status_t make_delivery(rr_server_group_t *g, uint32_t topic_id, const char *topic,
                                 uint32_t id, uint8_t form, uint32_t max_msgs, uint32_t max_bytes,
                                 rr_delivery_t **out)
{
	rr_topic_def_t def;
	rr_topic_marks_t *marks = rr_apply_topic_marks(g->replay.apply, topic_id);

	if (marks == NULL || rr_apply_topic_def(g->replay.apply, topic_id, &def) != RR_OK ||
	    def.partition_count > RR_TOPIC_PARTITIONS_MAX || (def.encrypted && !g->srv->has_kek)) {
		return RR_ERR_NOT_FOUND;
	}

	char dir[RR_PATH_MAX + RR_TOPIC_NAME_MAX + 48];

	if (rr_server_topic_dir(g, topic, dir, sizeof(dir)) != RR_OK) {
		return RR_ERR_INVALID;
	}

	rr_delivery_cfg_t cfg = {0};

	cfg.subscription_id = id;
	cfg.form = form;
	cfg.batch_max_messages = max_msgs;
	cfg.batch_max_bytes = max_bytes;
	cfg.window_messages = g->srv->cfg.global.window_messages;
	cfg.part_count = def.partition_count;
	cfg.dir = dir;
	cfg.kek = def.encrypted ? g->srv->kek : NULL;
	cfg.marks = marks;
	return rr_delivery_create(&cfg, out);
}

static size_t session_subs(const struct rr_server *srv, uint64_t session_id)
{
	size_t n = 0;

	for (const rr_sub_t *s = srv->subs; s != NULL; s = s->next) {
		n += s->session_id == session_id ? 1u : 0u;
	}

	return n;
}

/* True when this node serves the request. Otherwise the request is answered. */
static bool route(struct rr_server *srv, client_req_t *req, rr_net_subscribe_t *m,
                  uint32_t *topic_id, rr_server_group_t **group)
{
	uint32_t rid = rr_srvcl_request_id(req->body, req->len);
	uint32_t elsewhere = 0;
	rr_server_group_t *g = NULL;

	if (rr_net_subscribe_decode(req->body, req->len, m) != RR_OK || !rr_topic_name_valid(m->name) ||
	    !rr_topic_name_valid(m->topic)) {
		fail(srv, req, rid, RR_NET_ERR_BAD_REQUEST);
		return false;
	}

	/* Check the right before the lookup, so a client cannot find out which topics exist. */
	uint16_t code = rr_srvcl_topic_route(srv, req->principal, m->topic, RR_ACL_CONSUME, topic_id,
	                                     &g, &elsewhere);

	if (elsewhere != 0) {
		rr_srvcl_redirect_member(srv, elsewhere, rid, req->reply);
		rr_srvcl_complete(srv, req);
		return false;
	}

	if (code != 0) {
		if (code == RR_NET_ERR_DENIED) {
			RR_LOG_WARN(
			    "a client was denied a subscription: no ACL rule gives it consume on the topic");
		}

		fail(srv, req, rid, code);
		return false;
	}

	if (rr_srvcl_consumer_redirect(g, rid, req->reply)) {
		RR_LOG_DEBUG("a subscription on the leader was redirected to another node");
		rr_srvcl_complete(srv, req);
		return false;
	}

	if (*topic_id == 0 && rr_srvtwait_unknown(srv, req, rid)) {
		return false;
	}

	if (*topic_id == 0 || rr_server_topic_dropping(g, *topic_id)) {
		fail(srv, req, rid, RR_NET_ERR_UNKNOWN_TOPIC);
		return false;
	}

	*group = g;
	return true;
}

/* Ask for the SET that moves the cursor of a start. The request waits in cl_pending for it. */
static void move_start(struct rr_server *srv, client_req_t *req, rr_server_group_t *g,
                       uint32_t topic_id, const rr_net_subscribe_t *m, uint64_t target)
{
	uint32_t gen = 0;
	uint64_t unused = 0;
	uint64_t now = 0;

	if (rr_srvcl_pending_busy(srv, req)) {
		return;
	}

	/* The SET needs the generation of the replicated table, which may be behind the local one. */
	rr_srvcur_get(g, topic_id, m->name, 1, &gen, &unused);

	rr_status_t st = rr_srvcur_seek(g, topic_id, m->name, gen, target);

	if (st != RR_OK || rr_srvclock_us(&now) != RR_OK) {
		if (st == RR_ERR_DENIED) {
			fail(srv, req, m->request_id, RR_NET_ERR_NO_LEADER);
		} else {
			rr_srvcl_reply_status(srv, st != RR_OK ? st : RR_ERR_IO, m->request_id, req->reply);
			rr_srvcl_complete(srv, req);
		}

		return;
	}

	RR_LOG_INFO("the start of a subscription moves its cursor (topic_id = %u, start = %u, cursor = "
	            "%llu)",
	            (unsigned) topic_id, (unsigned) m->start, (unsigned long long) target);
	req->request_id = m->request_id;
	req->group = g;
	req->topic_id = topic_id;
	req->seek_gen = gen + 1u;
	req->seek_value = target;
	req->deadline_us = now + CLIENT_PENDING_US;
	memcpy(req->name, m->name, strlen(m->name) + 1u);
	srv->cl_pending = req;
}

/* The node has current state: check the start, open the subscription and answer. */
static void subscribe_now(struct rr_server *srv, client_req_t *req)
{
	rr_net_subscribe_t m;
	uint32_t topic_id = 0;
	rr_server_group_t *g = NULL;

	if (!route(srv, req, &m, &topic_id, &g)) {
		return;
	}

	uint32_t rid = m.request_id;
	uint64_t target = 0;
	uint16_t start_error = check_start(g, &m, topic_id, &target);

	if (start_error != 0) {
		fail(srv, req, rid, start_error);
		return;
	}

	for (const rr_sub_t *s = srv->subs; s != NULL; s = s->next) {
		if (same_stream(s, topic_id, m.name) && s->session_id == req->session_id) {
			fail(srv, req, rid, RR_NET_ERR_BAD_REQUEST);
			return;
		}
	}

	if (srv->sub_count >= RR_SERVER_SUBS_MAX || srv->sub_next_id == UINT32_MAX ||
	    session_subs(srv, req->session_id) >= RR_NET_CLIENT_FEEDS_MAX) {
		fail(srv, req, rid, RR_NET_ERR_LIMIT);
		return;
	}

	if (target != 0) {
		move_start(srv, req, g, topic_id, &m, target);
		return;
	}

	const rr_global_config_t *c = &srv->cfg.global;
	uint32_t max_msgs = m.form == RR_NET_SUB_MESSAGE
	                        ? 1u
	                        : clamp(m.batch_max_messages, c->batch_messages, c->batch_max_messages);
	uint32_t max_bytes = clamp(m.batch_max_bytes, c->batch_bytes, c->batch_max_bytes);
	rr_sub_t *s = RR_NEW(RR_MEM_DELIVERY, rr_sub_t);
	size_t principal_len = strlen(req->principal) + 1u;
	char *principal = rr_alloc(RR_MEM_DELIVERY, principal_len);

	if (s == NULL || principal == NULL) {
		rr_free(principal);
		rr_free(s);
		fail(srv, req, rid, RR_NET_ERR_BUSY);
		return;
	}

	memcpy(principal, req->principal, principal_len);
	s->principal = principal;
	s->id = srv->sub_next_id + 1u;

	rr_status_t st =
	    make_delivery(g, topic_id, m.topic, s->id, m.form, max_msgs, max_bytes, &s->delivery);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot open a delivery, status %d (topic_id = %u)", (int) st,
		             (unsigned) topic_id);
		rr_free(s->principal);
		rr_free(s);
		fail(srv, req, rid, st == RR_ERR_NOMEM ? RR_NET_ERR_BUSY : RR_NET_ERR_INTERNAL);
		return;
	}

	srv->sub_next_id = s->id;
	s->group = g;
	s->session_id = req->session_id;
	s->topic_id = topic_id;
	memcpy(s->name, m.name, strlen(m.name) + 1u);
	memcpy(s->topic, m.topic, strlen(m.topic) + 1u);

	/* The subscription waits as a standby until an applied lease names it: one consumer delivers.
	 */
	st = rr_srvlease_request(g, topic_id, m.name, req->session_id);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot ask for a lease, status %d (topic_id = %u)", (int) st,
		             (unsigned) topic_id);
		rr_delivery_release(s->delivery);
		rr_free(s->principal);
		rr_free(s);
		fail(srv, req, rid, st == RR_ERR_NOMEM ? RR_NET_ERR_BUSY : RR_NET_ERR_INTERNAL);
		return;
	}

	g->sub_reconcile = true;

	rr_sub_t **tail = &srv->subs;

	while (*tail != NULL) {
		tail = &(*tail)->next;
	}

	list_lock(srv);
	*tail = s;
	srv->sub_count++;
	list_unlock(srv);

	rr_net_subscribe_ok_t ok = {0};

	rr_srvcur_get(g, topic_id, m.name, 0, &ok.generation, &ok.cursor);

	if (ok.cursor == 0) {
		ok.cursor = first_left(g, topic_id) - 1u;
	}

	ok.request_id = m.request_id;
	ok.subscription_id = s->id;
	ok.batch_max_messages = max_msgs;
	ok.batch_max_bytes = max_bytes;
	rr_net_subscribe_ok_encode(&ok, req->reply->body);
	req->reply->type = RR_NET_FRAME_SUBSCRIBE_OK;
	req->reply->len = RR_NET_SUBSCRIBE_OK_BYTES;

	/* The connection holds its own reference and releases it when it ends. */
	rr_delivery_retain(s->delivery);
	req->reply->feed = s->delivery;
	req->reply->feed_key = s->group->id;
	rr_srvcl_complete(srv, req);
}

/*
 * The cursor and the generation that SUBSCRIBE_OK carries, and the start check, need state that is
 * no older than the request: the request waits until this node has applied a read index.
 */
void rr_srvsub_subscribe(struct rr_server *srv, client_req_t *req)
{
	rr_net_subscribe_t m;
	uint32_t topic_id = 0;
	rr_server_group_t *g = NULL;
	uint64_t now = 0;

	if (!route(srv, req, &m, &topic_id, &g)) {
		return;
	}

	if (rr_srvclock_us(&now) != RR_OK || rr_srvread_ask(g, &req->index) != RR_OK) {
		fail(srv, req, m.request_id, RR_NET_ERR_INTERNAL);
		return;
	}

	req->request_id = m.request_id;
	req->group = g;
	req->deadline_us =
	    now + SUB_WAIT_ELECTIONS * rr_consensus_election_timer_ms(g->consensus) * 1000ull;
	req->wait_next = NULL;

	if (g->sub_wait_tail != NULL) {
		g->sub_wait_tail->wait_next = req;
	} else {
		g->sub_wait_head = req;
	}

	g->sub_wait_tail = req;
}

void rr_srvsub_wait_tick(rr_server_group_t *g)
{
	client_req_t **link = &g->sub_wait_head;
	client_req_t *tail = NULL;
	uint64_t now = 0;

	if (*link == NULL || rr_srvclock_us(&now) != RR_OK) {
		return;
	}

	while (*link != NULL) {
		client_req_t *req = *link;
		bool current = rr_srvread_current(g, req->index);

		if (!current && now < req->deadline_us) {
			tail = req;
			link = &req->wait_next;
			continue;
		}

		*link = req->wait_next;

		if (*link == NULL) {
			g->sub_wait_tail = tail;
		}

		if (current) {
			subscribe_now(g->srv, req);
		} else if (rr_srvread_answered(g, req->index)) {
			RR_LOG_WARN("a subscription was refused: this node did not apply the read index in "
			            "time (group = %u)",
			            (unsigned) g->id);
			fail(g->srv, req, req->request_id, RR_NET_ERR_BUSY);
		} else {
			RR_LOG_WARN("a subscription was refused: no leader confirmed a read index in time "
			            "(group = %u)",
			            (unsigned) g->id);
			fail(g->srv, req, req->request_id, RR_NET_ERR_NO_LEADER);
		}
	}
}

/* ACK has no reply. A frame that does not pass is dropped: it is stale, or the client is wrong. */
void rr_srvsub_ack(struct rr_server *srv, client_req_t *req)
{
	rr_net_ack_t m;

	req->reply->type = 0;

	if (rr_net_ack_decode(req->body, req->len, &m) == RR_OK) {
		for (const rr_sub_t *s = srv->subs; s != NULL; s = s->next) {
			if (s->id != m.subscription_id || s->session_id != req->session_id) {
				continue;
			}

			rr_server_group_t *g = NULL;
			uint32_t topic_id = 0;
			uint16_t code =
			    rr_srvcl_topic_access(srv, req->principal, s->topic, RR_ACL_CONSUME, &topic_id, &g);

			if (code == RR_NET_ERR_DENIED) {
				RR_LOG_WARN(
				    "an ack was dropped: no ACL rule gives the client consume on the topic");
			} else if (code != 0) {
				RR_LOG_DEBUG("an ack was dropped: the topic is changing");
			} else if (rr_delivery_ack(s->delivery, m.generation, m.sequence) == RR_OK) {
				/* The window moved: the completion below makes the connection look again. */
				rr_status_t st =
				    rr_srvcur_ack(s->group, s->topic_id, s->name, m.generation, m.sequence);

				if (st != RR_OK) {
					RR_LOG_DEBUG("an ack was not recorded, status %d", (int) st);
				}
			} else {
				RR_LOG_DEBUG("an ack was dropped: stale generation or a sequence never sent");
			}

			break;
		}
	}

	rr_srvcl_complete(srv, req);
}

/* The cursor that a SEEK sets. 0, or the error code for a request that cannot be served. */
static uint16_t seek_cursor(const rr_sub_t *s, const rr_net_seek_t *m, uint64_t *cursor)
{
	uint64_t next_seq = 0;
	uint64_t first = first_left(s->group, s->topic_id);

	if (rr_apply_topic_next_seq(s->group->replay.apply, s->topic_id, &next_seq) != RR_OK) {
		return RR_NET_ERR_BAD_REQUEST;
	}

	switch (m->kind) {
		case RR_NET_SEEK_SEQUENCE:
			/* The next message sent has this sequence. The tail itself is allowed. */
			*cursor = m->value - 1u;

			if (m->value >= 1u && m->value < first) {
				return RR_NET_ERR_CURSOR_BEHIND_RETENTION;
			}

			return m->value >= 1u && m->value <= next_seq ? 0 : RR_NET_ERR_BAD_REQUEST;
		case RR_NET_SEEK_EARLIEST:
			*cursor = first - 1u;
			return 0;
		case RR_NET_SEEK_LATEST:
			*cursor = next_seq - 1u;
			return 0;
		default:
			return RR_NET_ERR_BAD_REQUEST;
	}
}

void rr_srvsub_seek(struct rr_server *srv, client_req_t *req)
{
	rr_net_seek_t m;
	uint32_t rid = rr_srvcl_request_id(req->body, req->len);
	uint64_t cursor = 0;
	uint64_t now = 0;

	if (rr_srvcl_pending_busy(srv, req)) {
		return;
	}

	if (rr_net_seek_decode(req->body, req->len, &m) != RR_OK) {
		fail(srv, req, rid, RR_NET_ERR_BAD_REQUEST);
		return;
	}

	const rr_sub_t *s = find_sub(srv, req->session_id, m.subscription_id);

	if (s == NULL) {
		fail(srv, req, rid, RR_NET_ERR_UNKNOWN_SUBSCRIPTION);
		return;
	}

	rr_server_group_t *g = NULL;
	uint32_t topic_id = 0;
	uint16_t code =
	    rr_srvcl_topic_access(srv, req->principal, s->topic, RR_ACL_CONSUME, &topic_id, &g);

	if (code != 0) {
		if (code == RR_NET_ERR_DENIED) {
			RR_LOG_WARN("a seek was denied: no ACL rule gives the client consume on the topic");
		}

		fail(srv, req, rid, code);
		return;
	}

	uint16_t seek_error =
	    rr_delivery_is_active(s->delivery) ? seek_cursor(s, &m, &cursor) : RR_NET_ERR_STANDBY;

	if (seek_error != 0) {
		fail(srv, req, rid, seek_error);
		return;
	}

	uint32_t gen = 0;
	uint64_t unused = 0;

	/* The SET needs the generation of the replicated table, which may be behind the local one. */
	rr_srvcur_get(s->group, s->topic_id, s->name, 1, &gen, &unused);

	rr_status_t st = rr_srvcur_seek(s->group, s->topic_id, s->name, gen, cursor);

	if (st != RR_OK || rr_srvclock_us(&now) != RR_OK) {
		if (st == RR_ERR_DENIED) {
			rr_srvcl_set_error(req->reply, rid, RR_NET_ERR_NO_LEADER);
			rr_srvcl_complete(srv, req);
		} else {
			rr_srvcl_reply_status(srv, st != RR_OK ? st : RR_ERR_IO, rid, req->reply);
			rr_srvcl_complete(srv, req);
		}

		return;
	}

	req->request_id = rid;
	req->group = s->group;
	req->topic_id = s->topic_id;
	req->seek_sub = s->id;
	req->seek_gen = gen + 1u;
	req->seek_value = cursor;
	req->deadline_us = now + CLIENT_PENDING_US;
	memcpy(req->name, s->name, strlen(s->name) + 1u);
	srv->cl_pending = req;
}

bool rr_srvsub_seek_answer(struct rr_server *srv, client_req_t *req)
{
	const rr_cursor_t *row =
	    rr_cursor_table_find(rr_apply_cursors(req->group->replay.apply), req->topic_id, req->name);
	uint32_t gen = row != NULL ? row->generation : 0;
	uint64_t now = 0;

	if (gen < req->seek_gen) {
		if (rr_srvclock_us(&now) == RR_OK && now <= req->deadline_us) {
			return false;
		}

		rr_srvcl_set_error(req->reply, req->request_id, RR_NET_ERR_BUSY);
		return true;
	}

	/* Another SEEK of the same stream got there first, or the SET was dropped: try again. */
	if (row == NULL || gen != req->seek_gen || row->value != req->seek_value) {
		rr_srvcl_set_error(req->reply, req->request_id, RR_NET_ERR_BUSY);
		return true;
	}

	const rr_sub_t *s = find_sub(srv, req->session_id, req->seek_sub);

	if (s == NULL) {
		rr_srvcl_set_error(req->reply, req->request_id, RR_NET_ERR_UNKNOWN_SUBSCRIPTION);
		return true;
	}

	/* The SEEK_OK answers this connection's request: its completion makes it look again. */
	restart(s, gen, row->value);

	rr_net_seek_ok_t ok = {req->request_id, gen, row->value};

	rr_net_seek_ok_encode(&ok, req->reply->body);
	req->reply->type = RR_NET_FRAME_SEEK_OK;
	req->reply->len = RR_NET_SEEK_OK_BYTES;
	return true;
}

void rr_srvsub_start_answer(struct rr_server *srv, client_req_t *req)
{
	const rr_cursor_t *row =
	    rr_cursor_table_find(rr_apply_cursors(req->group->replay.apply), req->topic_id, req->name);
	uint32_t gen = row != NULL ? row->generation : 0;
	uint64_t now = 0;

	if (gen < req->seek_gen && rr_srvclock_us(&now) == RR_OK && now <= req->deadline_us) {
		return;
	}

	srv->cl_pending = NULL;

	if (gen < req->seek_gen) {
		fail(srv, req, req->request_id, RR_NET_ERR_BUSY);
		return;
	}

	/* A move is applied, this one or another of the stream: the checks run again on it. */
	subscribe_now(srv, req);
}
