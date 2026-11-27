#include <string.h>

#include "core/limits.h"
#include "core/log.h"
#include "core/mem.h"
#include "server/server.h"
#include "server_client_internal.h"

/* Defaults of the batch limits until they become settings. Guesses until the benchmark. */
#define SUB_BATCH_DEFAULT_MESSAGES 100u
#define SUB_BATCH_DEFAULT_BYTES (1u << 20)

static uint32_t clamp(uint32_t asked, uint32_t def, uint32_t max)
{
	uint32_t v = asked == 0 ? def : asked;

	return v > max ? max : v;
}

static bool same_stream(const rr_sub_t *s, uint32_t topic_id, const char *name)
{
	return s->topic_id == topic_id && strcmp(s->name, name) == 0;
}

/* The subscription starts, or starts again, from the cursor that this node holds. */
static void activate(const struct rr_server *srv, rr_sub_t *s)
{
	rr_server_cursor_get(srv, s->topic_id, s->name, 0, &s->generation, &s->position);
	s->active = true;
}

/* A standby of the same stream takes over from the oldest one. Raft thread. */
static void promote_standby(struct rr_server *srv, uint32_t topic_id, const char *name)
{
	for (rr_sub_t *s = srv->subs; s != NULL; s = s->next) {
		if (same_stream(s, topic_id, name)) {
			if (s->active) {
				return;
			}

			activate(srv, s);
			return;
		}
	}
}

static void unlink_sub(struct rr_server *srv, rr_sub_t **link)
{
	rr_sub_t *s = *link;
	bool was_active = s->active;
	uint32_t topic_id = s->topic_id;
	char name[RR_TOPIC_NAME_MAX];

	memcpy(name, s->name, sizeof(name));
	*link = s->next;
	srv->sub_count--;
	rr_free(s);

	if (was_active) {
		promote_standby(srv, topic_id, name);
	}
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

void rr_srvsub_close_all(struct rr_server *srv)
{
	while (srv->subs != NULL) {
		rr_sub_t *s = srv->subs;

		srv->subs = s->next;
		rr_free(s);
	}

	srv->sub_count = 0;
}

/* RR_OK when the start can be served with the cursor as it is. A start that needs a SEEK is not. */
static rr_status_t check_start(const struct rr_server *srv, const rr_net_subscribe_t *m,
                               uint32_t topic_id)
{
	uint32_t gen = 0;
	uint64_t value = 0;

	if (m->start == RR_NET_START_RESUME) {
		return RR_OK;
	}

	rr_server_cursor_get(srv, topic_id, m->name, 0, &gen, &value);
	return m->start == RR_NET_START_EARLIEST && value == 0 ? RR_OK : RR_ERR_UNIMPL;
}

static void fail(struct rr_server *srv, client_req_t *req, uint32_t rid, uint16_t code)
{
	rr_srvcl_set_error(req->reply, rid, code);
	rr_srvcl_complete(srv, req);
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
	if (!rr_server_authorize(srv, req->principal, m.topic, RR_ACL_CONSUME)) {
		RR_LOG_WARN(
		    "a client was denied a subscription: no ACL rule gives it consume on the topic");
		fail(srv, req, rid, RR_NET_ERR_DENIED);
		return;
	}

	if (rr_server_topic_find(srv, m.topic, &topic_id) != RR_OK) {
		fail(srv, req, rid, RR_NET_ERR_UNKNOWN_TOPIC);
		return;
	}

	if (check_start(srv, &m, topic_id) != RR_OK) {
		fail(srv, req, rid, RR_NET_ERR_BAD_REQUEST);
		return;
	}

	bool taken = false;

	for (const rr_sub_t *s = srv->subs; s != NULL; s = s->next) {
		if (same_stream(s, topic_id, m.name)) {
			if (s->session_id == req->session_id) {
				fail(srv, req, rid, RR_NET_ERR_BAD_REQUEST);
				return;
			}

			taken = true;
		}
	}

	if (srv->sub_count >= RR_SERVER_SUBS_MAX || srv->sub_next_id == UINT32_MAX) {
		fail(srv, req, rid, RR_NET_ERR_LIMIT);
		return;
	}

	rr_sub_t *s = RR_NEW(RR_MEM_DELIVERY, rr_sub_t);

	if (s == NULL) {
		fail(srv, req, rid, RR_NET_ERR_BUSY);
		return;
	}

	s->id = ++srv->sub_next_id;
	s->session_id = req->session_id;
	s->topic_id = topic_id;
	s->form = m.form;
	s->batch_max_messages =
	    m.form == RR_NET_SUB_MESSAGE
	        ? 1u
	        : clamp(m.batch_max_messages, SUB_BATCH_DEFAULT_MESSAGES, RR_NET_BATCH_COUNT_MAX);
	s->batch_max_bytes =
	    clamp(m.batch_max_bytes, SUB_BATCH_DEFAULT_BYTES, RR_MESSAGE_HARD_MAX_BYTES);
	memcpy(s->name, m.name, strlen(m.name) + 1u);

	/* A second connection for the same name waits as a standby: one connection delivers. */
	if (taken) {
		rr_server_cursor_get(srv, topic_id, m.name, 0, &s->generation, &s->position);
	} else {
		activate(srv, s);
	}

	rr_sub_t **tail = &srv->subs;

	while (*tail != NULL) {
		tail = &(*tail)->next;
	}

	*tail = s;
	srv->sub_count++;

	rr_net_subscribe_ok_t ok = {0};

	ok.request_id = m.request_id;
	ok.subscription_id = s->id;
	ok.generation = s->generation;
	ok.cursor = s->position;
	ok.batch_max_messages = s->batch_max_messages;
	ok.batch_max_bytes = s->batch_max_bytes;
	rr_net_subscribe_ok_encode(&ok, req->reply->body);
	req->reply->type = RR_NET_FRAME_SUBSCRIBE_OK;
	req->reply->len = RR_NET_SUBSCRIBE_OK_BYTES;
	rr_srvcl_complete(srv, req);
}
