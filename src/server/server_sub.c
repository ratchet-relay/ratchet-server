#include <string.h>

#include "ratchet/core/limits.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/clock.h"
#include "ratchet/server/server.h"
#include "server_client_internal.h"

_Static_assert(RR_CONFIG_BATCH_MESSAGES_MAX == RR_NET_BATCH_COUNT_MAX,
               "batch_max_messages must match the protocol limit");

void rr_srvsub_wake(struct rr_server *srv)
{
	uint64_t epoch = rr_apply_visible_epoch(srv->data.replay.apply);

	if (!srv->feed_wake && epoch == srv->feed_epoch) {
		return;
	}

	srv->feed_epoch = epoch;
	srv->feed_wake = false;
	rr_net_peers_wake_clients(srv->net);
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
static uint64_t sent_before(const struct rr_server *srv, uint32_t topic_id, const char *name,
                            uint32_t generation)
{
	const rr_cursor_t *row = rr_cursor_table_find(srv->sub_hw, topic_id, name);

	return row != NULL && row->generation == generation ? row->value : 0;
}

/* Start delivery from the cursor that this node holds. Messages sent before are flagged. */
static void activate(struct rr_server *srv, const rr_sub_t *s)
{
	uint32_t gen = 0;
	uint64_t cursor = 0;

	srv->feed_wake = true;
	rr_server_cursor_get(srv, s->topic_id, s->name, 0, &gen, &cursor);
	rr_delivery_activate(s->delivery, gen, cursor, sent_before(srv, s->topic_id, s->name, gen));
}

/* Remember what this node sent, so a later owner here flags the messages as redelivered. */
static void remember_sent(struct rr_server *srv, const rr_sub_t *s)
{
	uint32_t gen = 0;
	uint64_t sent = rr_delivery_sent(s->delivery, &gen);

	if (sent > 0) {
		rr_status_t st = rr_cursor_table_update(srv->sub_hw, s->topic_id, s->name, gen, sent);

		RR_UNUSED(st);
	}
}

/* True when the applied lease names this subscription as the owner of its stream. */
static bool owns_lease(const struct rr_server *srv, const rr_sub_t *s)
{
	uint32_t node = 0;
	uint64_t session = 0;

	return rr_server_lease_owner(srv, s->topic_id, s->name, &node, &session) != 0 &&
	       node == srv->cfg.global.node_id && session == s->session_id;
}

void rr_srvsub_reconcile(struct rr_server *srv)
{
	uint64_t epoch = rr_apply_lease_epoch(srv->data.replay.apply);

	if (!srv->sub_reconcile && epoch == srv->sub_lease_epoch) {
		return;
	}

	srv->sub_reconcile = false;
	srv->sub_lease_epoch = epoch;

	for (const rr_sub_t *s = srv->subs; s != NULL; s = s->next) {
		bool active = rr_delivery_is_active(s->delivery);
		bool owner = !srv->lease_fenced && owns_lease(srv, s);

		if (owner && !active) {
			activate(srv, s);
		} else if (!owner && active) {
			remember_sent(srv, s);
			rr_delivery_deactivate(s->delivery);
			srv->feed_wake = true;
		}
	}
}

static void unlink_sub(struct rr_server *srv, rr_sub_t **link)
{
	rr_sub_t *s = *link;

	if (rr_delivery_is_active(s->delivery)) {
		remember_sent(srv, s);
	}

	/* The release flushes the cursor first, so the next owner starts at this ack. */
	rr_status_t st = rr_server_lease_release(srv, s->topic_id, s->name, s->session_id);

	if (st != RR_OK) {
		RR_LOG_WARN("cannot release a lease, status %d (topic_id = %u)", (int) st,
		            (unsigned) s->topic_id);
	}

	list_lock(srv);
	*link = s->next;
	srv->sub_count--;
	list_unlock(srv);
	rr_delivery_release(s->delivery);
	rr_free(s);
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
			unlink_sub(srv, link);
			ended++;
		} else {
			link = &(*link)->next;
		}
	}

	srv->feed_wake = true;
	return ended;
}

void rr_srvsub_close_all(struct rr_server *srv)
{
	while (srv->subs != NULL) {
		rr_sub_t *s = srv->subs;

		list_lock(srv);
		srv->subs = s->next;
		srv->sub_count--;
		list_unlock(srv);
		rr_delivery_release(s->delivery);
		rr_free(s);
	}
}

/* The first sequence that is left in the topic. */
static uint64_t first_left(const struct rr_server *srv, uint32_t topic_id)
{
	const _Atomic uint64_t *first = rr_apply_topic_first(srv->data.replay.apply, topic_id);

	return first == NULL ? 1u : atomic_load_explicit(first, memory_order_acquire);
}

/*
 * 0 when the start can be served with the cursor as it is. A start that needs a SEEK is not, and a
 * cursor whose next message was deleted by retention fails closed. A cursor of 0 has taken nothing:
 * it is never behind.
 */
static uint16_t check_start(const struct rr_server *srv, const rr_net_subscribe_t *m,
                            uint32_t topic_id)
{
	uint32_t gen = 0;
	uint64_t value = 0;

	rr_server_cursor_get(srv, topic_id, m->name, 0, &gen, &value);

	if (m->start == RR_NET_START_RESUME) {
		return value != 0 && value + 1u < first_left(srv, topic_id)
		           ? RR_NET_ERR_CURSOR_BEHIND_RETENTION
				   : 0;
	}

	return m->start == RR_NET_START_EARLIEST && value == 0 ? 0 : RR_NET_ERR_BAD_REQUEST;
}

static void fail(struct rr_server *srv, client_req_t *req, uint32_t rid, uint16_t code)
{
	rr_srvcl_set_error(req->reply, rid, code);
	rr_srvcl_complete(srv, req);
}

/* Make the delivery of a subscription on a topic. Needs the config of the topic. */
static rr_status_t make_delivery(struct rr_server *srv, uint32_t topic_id, const char *topic,
                                 uint32_t id, uint8_t form, uint32_t max_msgs, uint32_t max_bytes,
                                 rr_delivery_t **out)
{
	rr_topic_def_t def;
	const _Atomic uint64_t *visible = rr_apply_topic_visible(srv->data.replay.apply, topic_id);

	if (visible == NULL || rr_apply_topic_def(srv->data.replay.apply, topic_id, &def) != RR_OK ||
	    def.partition_count > RR_TOPIC_PARTITIONS_MAX || (def.encrypted && !srv->has_kek)) {
		return RR_ERR_NOT_FOUND;
	}

	char dir[RR_PATH_MAX + RR_TOPIC_NAME_MAX + 48];

	if (rr_server_topic_dir(srv, topic, dir, sizeof(dir)) != RR_OK) {
		return RR_ERR_INVALID;
	}

	rr_delivery_cfg_t cfg = {0};

	cfg.subscription_id = id;
	cfg.form = form;
	cfg.batch_max_messages = max_msgs;
	cfg.batch_max_bytes = max_bytes;
	cfg.window_messages = srv->cfg.global.window_messages;
	cfg.part_count = def.partition_count;
	cfg.dir = dir;
	cfg.kek = def.encrypted ? srv->kek : NULL;
	cfg.visible = visible;
	cfg.first = rr_apply_topic_first(srv->data.replay.apply, topic_id);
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

void rr_srvsub_subscribe(struct rr_server *srv, client_req_t *req)
{
	rr_net_subscribe_t m;
	uint32_t rid = rr_srvcl_request_id(req->body, req->len);
	uint32_t topic_id = 0;

	if (rr_net_subscribe_decode(req->body, req->len, &m) != RR_OK || !rr_topic_name_valid(m.name) ||
	    !rr_topic_name_valid(m.topic)) {
		fail(srv, req, rid, RR_NET_ERR_BAD_REQUEST);
		return;
	}

	/* Check the right before the lookup, so a client cannot find out which topics exist. */
	uint16_t code = rr_srvcl_topic_access(srv, req->principal, m.topic, RR_ACL_CONSUME, &topic_id);

	if (code != 0) {
		if (code == RR_NET_ERR_DENIED) {
			RR_LOG_WARN(
			    "a client was denied a subscription: no ACL rule gives it consume on the topic");
		}

		fail(srv, req, rid, code);
		return;
	}

	if (rr_srvcl_consumer_redirect(srv, rid, req->reply)) {
		RR_LOG_DEBUG("a subscription on the leader was redirected to another node");
		rr_srvcl_complete(srv, req);
		return;
	}

	if (topic_id == 0 || rr_server_topic_dropping(srv, topic_id)) {
		fail(srv, req, rid, RR_NET_ERR_UNKNOWN_TOPIC);
		return;
	}

	uint16_t start_error = check_start(srv, &m, topic_id);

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

	const rr_global_config_t *g = &srv->cfg.global;
	uint32_t max_msgs = m.form == RR_NET_SUB_MESSAGE
	                        ? 1u
	                        : clamp(m.batch_max_messages, g->batch_messages, g->batch_max_messages);
	uint32_t max_bytes = clamp(m.batch_max_bytes, g->batch_bytes, g->batch_max_bytes);
	rr_sub_t *s = RR_NEW(RR_MEM_DELIVERY, rr_sub_t);

	if (s == NULL) {
		fail(srv, req, rid, RR_NET_ERR_BUSY);
		return;
	}

	s->id = srv->sub_next_id + 1u;

	rr_status_t st =
	    make_delivery(srv, topic_id, m.topic, s->id, m.form, max_msgs, max_bytes, &s->delivery);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot open a delivery, status %d (topic_id = %u)", (int) st,
		             (unsigned) topic_id);
		rr_free(s);
		fail(srv, req, rid, st == RR_ERR_NOMEM ? RR_NET_ERR_BUSY : RR_NET_ERR_INTERNAL);
		return;
	}

	srv->sub_next_id = s->id;
	s->session_id = req->session_id;
	s->topic_id = topic_id;
	memcpy(s->name, m.name, strlen(m.name) + 1u);
	memcpy(s->topic, m.topic, strlen(m.topic) + 1u);

	/* The subscription waits as a standby until an applied lease names it: one consumer delivers.
	 */
	st = rr_server_lease_request(srv, topic_id, m.name, req->session_id);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot ask for a lease, status %d (topic_id = %u)", (int) st,
		             (unsigned) topic_id);
		rr_delivery_release(s->delivery);
		rr_free(s);
		fail(srv, req, rid, st == RR_ERR_NOMEM ? RR_NET_ERR_BUSY : RR_NET_ERR_INTERNAL);
		return;
	}

	srv->sub_reconcile = true;

	rr_sub_t **tail = &srv->subs;

	while (*tail != NULL) {
		tail = &(*tail)->next;
	}

	list_lock(srv);
	*tail = s;
	srv->sub_count++;
	list_unlock(srv);

	rr_net_subscribe_ok_t ok = {0};

	rr_server_cursor_get(srv, topic_id, m.name, 0, &ok.generation, &ok.cursor);

	if (ok.cursor == 0) {
		ok.cursor = first_left(srv, topic_id) - 1u;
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
	rr_srvcl_complete(srv, req);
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

			uint32_t topic_id = 0;
			uint16_t code =
			    rr_srvcl_topic_access(srv, req->principal, s->topic, RR_ACL_CONSUME, &topic_id);

			if (code == RR_NET_ERR_DENIED) {
				RR_LOG_WARN(
				    "an ack was dropped: no ACL rule gives the client consume on the topic");
			} else if (code != 0) {
				RR_LOG_DEBUG("an ack was dropped: the topic is changing");
			} else if (rr_delivery_ack(s->delivery, m.generation, m.sequence) == RR_OK) {
				srv->feed_wake = true;
				rr_status_t st =
				    rr_server_cursor_ack(srv, s->topic_id, s->name, m.generation, m.sequence);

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
static uint16_t seek_cursor(const struct rr_server *srv, const rr_sub_t *s, const rr_net_seek_t *m,
                            uint64_t *cursor)
{
	uint64_t next_seq = 0;
	uint64_t first = first_left(srv, s->topic_id);

	if (rr_apply_topic_next_seq(srv->data.replay.apply, s->topic_id, &next_seq) != RR_OK) {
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

	uint32_t topic_id = 0;
	uint16_t code = rr_srvcl_topic_access(srv, req->principal, s->topic, RR_ACL_CONSUME, &topic_id);

	if (code != 0) {
		if (code == RR_NET_ERR_DENIED) {
			RR_LOG_WARN("a seek was denied: no ACL rule gives the client consume on the topic");
		}

		fail(srv, req, rid, code);
		return;
	}

	uint16_t seek_error = rr_delivery_is_active(s->delivery) ? seek_cursor(srv, s, &m, &cursor)
	                                                         : RR_NET_ERR_BAD_REQUEST;

	if (seek_error != 0) {
		fail(srv, req, rid, seek_error);
		return;
	}

	uint32_t gen = 0;
	uint64_t unused = 0;

	/* The SET needs the generation of the replicated table, which may be behind the local one. */
	rr_server_cursor_get(srv, s->topic_id, s->name, 1, &gen, &unused);

	rr_status_t st = rr_srvcur_seek(srv, s->topic_id, s->name, gen, cursor);

	if (st != RR_OK || rr_clock_monotonic_us(&now) != RR_OK) {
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
	    rr_cursor_table_find(rr_apply_cursors(srv->data.replay.apply), req->topic_id, req->name);
	uint32_t gen = row != NULL ? row->generation : 0;
	uint64_t now = 0;

	if (gen < req->seek_gen) {
		if (rr_clock_monotonic_us(&now) == RR_OK && now <= req->deadline_us) {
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

	uint32_t old_gen = 0;
	uint64_t sent = rr_delivery_sent(s->delivery, &old_gen);
	rr_status_t st =
	    rr_cursor_table_update(srv->cur_local, req->topic_id, req->name, gen, row->value);

	RR_UNUSED(st);

	/* What was sent before the SEEK and lies after the new cursor is sent again: flag it. */
	rr_delivery_activate(s->delivery, gen, row->value, sent);
	srv->feed_wake = true;

	rr_net_seek_ok_t ok = {req->request_id, gen, row->value};

	rr_net_seek_ok_encode(&ok, req->reply->body);
	req->reply->type = RR_NET_FRAME_SEEK_OK;
	req->reply->len = RR_NET_SEEK_OK_BYTES;
	return true;
}
