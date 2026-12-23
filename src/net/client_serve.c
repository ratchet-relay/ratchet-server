/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "net_client_internal.h"
#include "ratchet/abi/hooks.h"
#include "ratchet/core/assert.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/frame.h"

/* A client with no request for this long is closed. */
#define IDLE_US (300ull * 1000000ull)

/* Once a frame has started, its header, and then its body, must each finish in this time. */
#define FRAME_US (10ull * 1000000ull)

/* A guess: caps the ACKs handled after a failed write, so a live client cannot hold the loop. */
#define DRAIN_FRAMES_MAX 64u

/* A guess: rounds one connection runs in a row before the others of its loop get a turn. */
#define TURN_MAX 16u

#define REPLY_BUSY (RR_NET_SEND_BIT(RR_NET_SEND_HDR) | RR_NET_SEND_BIT(RR_NET_SEND_BODY))

static const rr_net_client_hooks_t *hooks_of(const rr_net_client_slot_t *s)
{
	return &s->owner->hooks;
}

static bool busy(const rr_net_client_slot_t *s, uint16_t bits)
{
	return (s->out.busy & bits) != 0;
}

static void begin_close(rr_net_client_slot_t *s)
{
	if (s->phase < RR_NET_PH_CLOSING) {
		s->phase = RR_NET_PH_CLOSING;
	}
}

static void unwatch(rr_net_client_slot_t *s)
{
	if (!s->registered) {
		return;
	}

	rr_status_t st = rr_evloop_remove(&s->loop->ev, &s->conn->sock);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot stop watching client session %llu, status %d",
		             (unsigned long long) s->session_id, (int) st);
	}

	s->registered = false;
	s->watch = 0;
}

/* Queue a frame of the connection itself, such as an error or the hello. */
static void queue_own(rr_net_client_slot_t *s, uint8_t type, const uint8_t *body, size_t len)
{
	size_t n = rr_net_client_frame_build(s->out.own, type, body, len);

	rr_net_send_push(&s->out, RR_NET_SEND_OWN, 0, s->out.own, n);
}

/* Send one error frame, then close. */
static void refuse(rr_net_client_slot_t *s, uint16_t code)
{
	uint8_t body[RR_NET_ERROR_BYTES];
	rr_net_error_t e = {0, code};

	rr_net_error_encode(&e, body);
	queue_own(s, RR_NET_FRAME_ERROR, body, sizeof(body));
	s->phase = RR_NET_PH_FLUSH;
}

_Static_assert(RR_NET_VERSION_REFUSED_BYTES <= RR_NET_SERVER_HELLO_BYTES,
               "VERSION_REFUSED fits the frames of the connection itself");

/* Send VERSION_REFUSED with the versions this node speaks, then close. */
static void refuse_version(rr_net_client_slot_t *s)
{
	uint8_t body[RR_NET_VERSION_REFUSED_BYTES];
	rr_net_version_refused_t v = {RR_NET_CLIENT_VERSION_MIN, RR_NET_CLIENT_VERSION};

	rr_net_version_refused_encode(&v, body);
	queue_own(s, RR_NET_FRAME_VERSION_REFUSED, body, sizeof(body));
	s->phase = RR_NET_PH_FLUSH;
}

static void queue_hello(rr_net_client_slot_t *s, uint64_t now)
{
	uint8_t body[RR_NET_SERVER_HELLO_BYTES];
	const rr_net_clients_t *cl = s->owner;
	uint32_t limit = atomic_load(&cl->max_in_flight);
	uint16_t agreed = s->hello.version;

	if (agreed > RR_NET_CLIENT_VERSION) {
		agreed = RR_NET_CLIENT_VERSION;
	}

	rr_net_server_hello_t h = {.version = agreed,
	                           .session_id = s->session_id,
	                           .max_message_bytes = cl->hooks.max_message_bytes,
	                           .max_frame_bytes = RR_NET_CLIENT_BODY_MAX,
	                           .txn_max_bytes = atomic_load(&cl->txn_max_bytes),
	                           .txn_max_messages = atomic_load(&cl->txn_max_messages),
	                           .txn_timeout_ms = atomic_load(&cl->txn_timeout_ms),
	                           .max_in_flight = limit};

	rr_net_server_hello_deprecation(agreed, RR_NET_CLIENT_VERSION, &h.flags, &h.last_version);
	rr_net_server_hello_encode(&h, body);
	s->limit = limit;
	queue_own(s, RR_NET_FRAME_SERVER_HELLO, body, sizeof(body));
	s->phase = RR_NET_PH_SERVING;
	s->idle_deadline = now + IDLE_US;
}

/* A request frame type that may be in flight with others of the connection. */
static bool pipelines(const rr_net_client_slot_t *s, uint8_t type)
{
	const rr_net_client_hooks_t *hk = hooks_of(s);

	return hk->pipelines != NULL && hk->pipelines(type);
}

/* A slot for the next request: the first one when it is free, else one from the pool. */
static rr_net_conn_req_t *take_slot(rr_net_client_slot_t *s)
{
	rr_net_conn_req_t *r = !s->req->in_use ? s->req : rr_net_conn_req_get(s);

	if (r != NULL) {
		r->in_use = true;
	}

	return r;
}

/* Give a slot back once its request is answered and its reply sent. A waiting frame may go on. */
static void recycle(rr_net_client_slot_t *s, rr_net_conn_req_t *r)
{
	r->in_use = false;
	s->slot_wait = false;
	rr_net_budget_unwait(s);
	rr_net_budget_give(s->owner, r->reserved);
	r->reserved = 0;
	rr_net_conn_req_put(r);
}

/* Put the request behind the others in flight and ask the server. r owns body from now on. */
static void ask(rr_net_client_slot_t *s, rr_net_conn_req_t *r, uint8_t kind, uint8_t type,
                uint8_t *body, size_t len)
{
	const rr_net_client_hooks_t *hk = hooks_of(s);
	rr_net_client_req_t *req = &r->pub;

	req->kind = kind;
	req->type = type;
	req->body = body;
	req->len = len;
	req->admitted = false;
	req->cls = RR_NET_CLASS_NORMAL;
	memset(&req->reply, 0, sizeof(req->reply));
	r->body = body;
	r->done = false;
	r->next = NULL;
	r->fenced = kind != RR_NET_CLIENT_REQ_FRAME || !pipelines(s, type);
	RR_ASSERT(kind != RR_NET_CLIENT_REQ_FRAME || s->in_flight < s->limit);

	if (s->tail != NULL) {
		s->tail->next = r;
	} else {
		s->head = r;
	}

	s->tail = r;
	s->in_flight++;
	s->fenced += r->fenced ? 1u : 0u;

	/* Only this thread reads done of a request that handle answered: no lock. */
	if (hk->handle(hk->ctx, s->session_id, s->principal, req) == RR_NET_CLIENT_DONE) {
		r->done = true;
	}
}

static void on_answer(rr_net_client_slot_t *s, rr_net_conn_req_t *r, uint64_t now);

/* Answer the requests in the order they were read, while one reply at a time fits the queue. */
static void advance(rr_net_client_slot_t *s, uint64_t now, bool *progress)
{
	while (s->phase != RR_NET_PH_DONE) {
		if (s->sending != NULL) {
			bool sends = s->phase == RR_NET_PH_SERVING || s->phase == RR_NET_PH_FLUSH;

			if (busy(s, REPLY_BUSY) && sends) {
				return;
			}

			/* Draining or closing sends nothing more: what waits would hold the next answer. */
			if (busy(s, REPLY_BUSY)) {
				rr_net_send_clear(&s->out);
			}

			recycle(s, s->sending);
			s->sending = NULL;
		}

		rr_net_conn_req_t *r = s->head;

		if (r == NULL || !rr_net_client_loop_done(r)) {
			return;
		}

		s->head = r->next;

		if (s->head == NULL) {
			s->tail = NULL;
		}

		r->next = NULL;
		s->in_flight--;
		s->fenced -= r->fenced ? 1u : 0u;
		*progress = true;
		on_answer(s, r, now);
	}
}

/* An ADMIT on the first slot, which is free: nothing is in flight. */
static void ask_admit(rr_net_client_slot_t *s, uint64_t now)
{
	bool progress = false;
	rr_net_conn_req_t *r = take_slot(s);

	RR_ASSERT(r == s->req);
	ask(s, r, RR_NET_CLIENT_REQ_ADMIT, 0, NULL, 0);
	advance(s, now, &progress);
}

/* Take a place in a pool, asking for the class of the principal once when it can matter. */
static void claim(rr_net_client_slot_t *s, bool have_cls, int cls, uint64_t now)
{
	rr_net_clients_t *cl = s->owner;

	if (rr_net_clients_claim_normal(cl, s) ||
	    (have_cls && rr_net_clients_claim_class(cl, s, cls))) {
		queue_hello(s, now);
		return;
	}

	if (!have_cls && (hooks_of(s)->asks & RR_NET_CLIENT_ASK_ADMIT) != 0 &&
	    rr_net_clients_has_reserve(cl)) {
		s->phase = RR_NET_PH_ADMIT;
		s->restricted = false;
		ask_admit(s, now);
		return;
	}

	RR_LOG_DEBUG("refused client session %llu: no free connection for its class",
	             (unsigned long long) s->session_id);
	refuse(s, RR_NET_ERR_TOO_MANY_CONNECTIONS);
}

/* A new connection: check its hello and the limits, then send the hello or a refusal. */
static void start(rr_net_client_slot_t *s, uint64_t now)
{
	rr_net_clients_t *cl = s->owner;

	s->last_rx_us = now;
	s->last_tx_us = now;
	s->req = rr_net_conn_req_create(cl->hooks.req_bytes, s);

	if (s->req == NULL) {
		RR_LOG_WARN("closing client session %llu: no memory for its request",
		            (unsigned long long) s->session_id);
		begin_close(s);
		return;
	}

	rr_status_t st = rr_evloop_add(&s->loop->ev, &s->conn->sock, 0, s);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot watch client session %llu, status %d",
		             (unsigned long long) s->session_id, (int) st);
		begin_close(s);
		return;
	}

	s->registered = true;

	if (s->hello.version < RR_NET_CLIENT_VERSION_MIN) {
		RR_LOG_WARN("client session %llu speaks protocol versions up to %u, this node %u to %u",
		            (unsigned long long) s->session_id, (unsigned) s->hello.version,
		            (unsigned) RR_NET_CLIENT_VERSION_MIN, (unsigned) RR_NET_CLIENT_VERSION);
		refuse_version(s);
		return;
	}

	if (s->hello.version > RR_NET_CLIENT_VERSION) {
		RR_LOG_DEBUG("client session %llu asks protocol version %u, agreed %u",
		             (unsigned long long) s->session_id, (unsigned) s->hello.version,
		             (unsigned) RR_NET_CLIENT_VERSION);
	}

	if (atomic_load(&cl->refusing)) {
		RR_LOG_DEBUG("refused client session %llu: the node is stopping",
		             (unsigned long long) s->session_id);
		refuse(s, RR_NET_ERR_STOPPING);
	} else if (!atomic_load(&cl->restricted)) {
		claim(s, false, RR_NET_CLASS_NORMAL, now);
	} else if ((cl->hooks.asks & RR_NET_CLIENT_ASK_ADMIT) == 0) {
		refuse(s, RR_NET_ERR_NOT_ACCEPTING);
	} else {
		s->phase = RR_NET_PH_ADMIT;
		s->restricted = true;
		ask_admit(s, now);
	}
}

static void drop_reply(const rr_net_client_slot_t *s, rr_net_client_reply_t *reply)
{
	const rr_net_client_hooks_t *hk = hooks_of(s);

	rr_free(reply->big);
	reply->big = NULL;

	if (reply->feed != NULL && hk->feed_release != NULL) {
		hk->feed_release(hk->ctx, reply->feed);
	}

	reply->feed = NULL;
}

/* Queue the reply. It is sent from the request slot, which stays put until it is sent. */
static bool queue_reply(rr_net_client_slot_t *s, rr_net_client_reply_t *reply)
{
	const uint8_t *body = reply->big != NULL ? reply->big : reply->body;
	size_t max = reply->big != NULL ? RR_NET_CLIENT_BODY_MAX : RR_NET_CLIENT_REPLY_MAX;

	if (reply->type == 0 || reply->len > max) {
		rr_free(reply->big);
		reply->big = NULL;
		return reply->type == 0;
	}

	rr_net_frame_header_encode(s->out.hdr, reply->type, body, (uint32_t) reply->len);
	rr_net_send_push(&s->out, RR_NET_SEND_HDR, 0, s->out.hdr, sizeof(s->out.hdr));

	if (reply->len > 0) {
		rr_net_send_push(&s->out, RR_NET_SEND_BODY, 0, body, reply->len);
	}

	s->out.big = reply->big;
	reply->big = NULL;
	return true;
}

/* A place whose feed is over with no frame left to send, or RR_NET_CLIENT_FEEDS_MAX for none. */
static size_t ended_place(const rr_net_client_slot_t *s)
{
	const rr_net_client_hooks_t *hk = hooks_of(s);

	for (size_t i = 0; hk->feed_over != NULL && i < s->feed_count; i++) {
		if (!busy(s, RR_NET_SEND_FEED_BIT(i)) && hk->feed_over(hk->ctx, s->feeds[i])) {
			return i;
		}
	}

	return RR_NET_CLIENT_FEEDS_MAX;
}

/*
 * The answer to a request frame. Rule A: a feed starts only after its reply is queued. The slot
 * stays put while its reply is in the send queue.
 */
static void after_frame(rr_net_client_slot_t *s, rr_net_conn_req_t *r, uint64_t now)
{
	const rr_net_client_hooks_t *hk = hooks_of(s);
	rr_net_client_reply_t *reply = &r->pub.reply;

	r->pub.body = NULL;
	rr_free(r->body);
	r->body = NULL;

	if (s->phase != RR_NET_PH_SERVING || s->peer_gone) {
		drop_reply(s, reply);
		recycle(s, r);

		if (s->phase == RR_NET_PH_SERVING) {
			s->phase = RR_NET_PH_DRAINING;
		}

		return;
	}

	if (reply->end) {
		RR_LOG_DEBUG("closing client session %llu: the outcome of its request is not known here",
		             (unsigned long long) s->session_id);
		drop_reply(s, reply);
		recycle(s, r);
		begin_close(s);
		return;
	}

	void *feed = reply->feed;
	uint32_t feed_key = reply->feed_key;
	size_t place = s->feed_count;

	reply->feed = NULL;

	if (feed != NULL && hk->feed_release != NULL && place == RR_NET_CLIENT_FEEDS_MAX) {
		place = ended_place(s);

		if (place == RR_NET_CLIENT_FEEDS_MAX) {
			RR_LOG_WARN("closing client session %llu: a new feed finds all %u places of the "
			            "connection taken",
			            (unsigned long long) s->session_id, (unsigned) RR_NET_CLIENT_FEEDS_MAX);
			hk->feed_release(hk->ctx, feed);
			drop_reply(s, reply);
			recycle(s, r);
			refuse(s, RR_NET_ERR_LIMIT);
			return;
		}
	}

	if (!queue_reply(s, reply)) {
		if (feed != NULL && hk->feed_release != NULL) {
			hk->feed_release(hk->ctx, feed);
		}

		recycle(s, r);
		begin_close(s);
		return;
	}

	if (reply->type != 0) {
		s->sending = r;
	} else {
		recycle(s, r);
	}

	if (feed != NULL && hk->feed_release != NULL) {
		if (place < s->feed_count) {
			rr_net_client_loop_unlink_feed(s, place);
			hk->feed_release(hk->ctx, s->feeds[place]);
		} else {
			s->feed_count++;
		}

		/* The place holds the feed from here, linked or not: the close releases it once. */
		s->feeds[place] = feed;

		if (!rr_net_client_loop_link(s, place, feed_key)) {
			/* A feed that no wake can reach would stall: end the connection instead. */
			RR_LOG_ERROR("closing client session %llu: no memory for the key of a new feed",
			             (unsigned long long) s->session_id);
			begin_close(s);
			return;
		}
	}

	/* An answer can open a feed or its window (ACK, SEEK): look at the feeds again. */
	s->feeds_due = true;
	s->idle_deadline = now + IDLE_US;
}

/* The connection let go of everything: tell the extensions and free the slot for reuse. */
static void finish(rr_net_client_slot_t *s)
{
	unwatch(s);

	if (s->established) {
		RR_LOG_DEBUG("client session %llu is down", (unsigned long long) s->session_id);
	}

	if (rr_hooks_active()) {
		rr_ext_disconnect_event_t ev = {0};

		ev.established = s->established ? 1u : 0u;
		ev.session_id = s->session_id;
		ev.principal_hash = s->principal_hash;
		ev.principal = s->principal;
		ev.start_us = s->start_us;
		rr_hooks_on_disconnect(&ev);
	}

	rr_net_clients_release(s->owner, s);
	rr_net_conn_free(s->conn);
	s->conn = NULL;
	RR_ASSERT(s->head == NULL && s->sending == NULL && s->next == NULL);
	rr_net_budget_leave(s);
	rr_net_conn_req_destroy(s->req);
	s->req = NULL;
	s->phase = RR_NET_PH_DONE;
	s->loop->any_done = true;
}

static void release_feeds(rr_net_client_slot_t *s)
{
	const rr_net_client_hooks_t *hk = hooks_of(s);

	rr_net_client_loop_unlink(s);

	for (size_t i = 0; i < s->feed_count; i++) {
		hk->feed_release(hk->ctx, s->feeds[i]);
	}

	s->feed_count = 0;
}

/* Wait for every request in flight, drop what waits to go out, tell the server, then end. */
static void close_step(rr_net_client_slot_t *s, uint64_t now, bool *progress)
{
	if (s->head != NULL) {
		return;
	}

	rr_net_send_clear(&s->out);

	if (s->sending != NULL) {
		recycle(s, s->sending);
		s->sending = NULL;
	}

	if (s->next != NULL) {
		recycle(s, s->next);
		s->next = NULL;
	}

	release_feeds(s);
	rr_free(s->body);
	s->body = NULL;

	if (s->req != NULL && s->established && !s->closed_asked &&
	    (hooks_of(s)->asks & RR_NET_CLIENT_ASK_CLOSED) != 0) {
		s->closed_asked = true;
		ask(s, take_slot(s), RR_NET_CLIENT_REQ_CLOSED, 0, NULL, 0);
		advance(s, now, progress);
		return;
	}

	finish(s);
}

static void on_answer(rr_net_client_slot_t *s, rr_net_conn_req_t *r, uint64_t now)
{
	uint8_t kind = r->pub.kind;
	bool admitted = r->pub.admitted;
	int cls = r->pub.cls;

	if (kind == RR_NET_CLIENT_REQ_FRAME) {
		after_frame(s, r, now);
		return;
	}

	recycle(s, r);

	switch (kind) {
		case RR_NET_CLIENT_REQ_ADMIT:
			if (s->phase == RR_NET_PH_ADMIT) {
				if (s->restricted && !admitted) {
					refuse(s, RR_NET_ERR_NOT_ACCEPTING);
				} else {
					claim(s, true, cls, now);
				}
			} else if (s->phase == RR_NET_PH_SERVING && !admitted) {
				RR_LOG_DEBUG("closing client session %llu: the node does not accept clients",
				             (unsigned long long) s->session_id);
				refuse(s, RR_NET_ERR_NOT_ACCEPTING);
			}

			break;
		default:
			finish(s);
			break;
	}
}

/*
 * Read into buf until it holds need bytes: RR_NET_IO_DONE when it does, else the wait it needs or
 * CLOSED. Any byte counts as a sign of life.
 */
static rr_net_io_t read_into(rr_net_client_slot_t *s, uint8_t *buf, size_t need, size_t *have,
                             uint64_t now, bool *progress)
{
	while (*have < need) {
		size_t n = 0;
		rr_net_io_t r = rr_net_conn_read(s->conn, buf + *have, need - *have, &n);

		s->read_blocked_on_write = r == RR_NET_IO_WANT_WRITE;

		if (r != RR_NET_IO_DONE) {
			return r;
		}

		if (n == 0) {
			return RR_NET_IO_WANT_READ;
		}

		if (*have == 0 && buf == s->hdr) {
			s->frame_deadline = now + FRAME_US;
		}

		*have += n;
		s->last_rx_us = now;
		*progress = true;
	}

	return RR_NET_IO_DONE;
}

static bool is_request(uint8_t type)
{
	switch (type) {
		case RR_NET_FRAME_TOPIC_CREATE:
		case RR_NET_FRAME_ACL_CHANGE:
		case RR_NET_FRAME_ACL_LIST:
		case RR_NET_FRAME_TOPIC_LIST:
		case RR_NET_FRAME_TOPIC_DROP:
		case RR_NET_FRAME_TOPIC_ALTER:
		case RR_NET_FRAME_TOPIC_EXT:
		case RR_NET_FRAME_EXT_COMMAND:
		case RR_NET_FRAME_HEALTH:
		case RR_NET_FRAME_NODE_LIST:
		case RR_NET_FRAME_GROUP_LIST:
		case RR_NET_FRAME_SAMPLE:
		case RR_NET_FRAME_MEMBER_ADD:
		case RR_NET_FRAME_MEMBER_PROMOTE:
		case RR_NET_FRAME_MEMBER_REMOVE:
		case RR_NET_FRAME_LEADER_TRANSFER:
		case RR_NET_FRAME_FOUND_PREPARE:
		case RR_NET_FRAME_FOUND_COMMIT:
		case RR_NET_FRAME_FOUND_ABORT:
		case RR_NET_FRAME_SETTING_SET:
		case RR_NET_FRAME_BEGIN:
		case RR_NET_FRAME_PUBLISH:
		case RR_NET_FRAME_COMMIT:
		case RR_NET_FRAME_ROLLBACK:
		case RR_NET_FRAME_PREPARE:
		case RR_NET_FRAME_SUBSCRIBE:
		case RR_NET_FRAME_ACK:
		case RR_NET_FRAME_SEEK:
		case RR_NET_FRAME_PING:
		case RR_NET_FRAME_PONG:
			return true;
		default:
			return false;
	}
}

/* A frame that may be applied while what was queued before it has not gone out yet. */
static bool replyless(uint8_t type)
{
	return type == RR_NET_FRAME_ACK || type == RR_NET_FRAME_PING || type == RR_NET_FRAME_PONG;
}

/* A request taken alone. PING and PONG are no requests: they never wait for one. */
static bool alone(const rr_net_client_slot_t *s, uint8_t type)
{
	return type != RR_NET_FRAME_PING && type != RR_NET_FRAME_PONG && !pipelines(s, type);
}

/*
 * A whole header that waits: a request until the send queue is empty, one taken alone until
 * nothing is in flight, and any until a slot is free again.
 */
static bool held(const rr_net_client_slot_t *s)
{
	if (s->in_body || s->hdr_got != sizeof(s->hdr)) {
		return false;
	}

	if (s->out.count > 0 && !replyless(s->body_type)) {
		return true;
	}

	if (s->in_flight > 0 && alone(s, s->body_type)) {
		return true;
	}

	return (s->slot_wait || s->budget_wait) && (s->in_flight > 0 || s->sending != NULL);
}

/*
 * Read the next whole frame: the header, then the body into a buffer of its own size (most frames
 * are small, a message can be 8 MB). RR_NET_IO_DONE when s->body holds it, checked. A request
 * other than an ACK is read only once everything queued before it went out, as when a write
 * blocked: if the link then fails, the node has applied nothing whose answer it could not send.
 */
static rr_net_io_t read_frame(rr_net_client_slot_t *s, uint64_t now, bool *progress)
{
	if (!s->in_body) {
		rr_net_io_t r = read_into(s, s->hdr, sizeof(s->hdr), &s->hdr_got, now, progress);
		rr_net_frame_header_t fh;

		if (r != RR_NET_IO_DONE) {
			return r;
		}

		/* Any frame that is not a request of this version ends the connection. */
		if (rr_net_frame_header_decode(s->hdr, &fh) != RR_OK || !is_request(fh.type)) {
			RR_LOG_DEBUG("closing client session %llu: unexpected frame",
			             (unsigned long long) s->session_id);
			return RR_NET_IO_CLOSED;
		}

		s->body_type = fh.type;

		if (held(s)) {
			return RR_NET_IO_WANT_WRITE;
		}

		if (fh.type != RR_NET_FRAME_PING && fh.type != RR_NET_FRAME_PONG && s->next == NULL) {
			s->next = take_slot(s);

			if (s->next == NULL) {
				/* An own request in flight gives its slot back, and then this frame goes on. */
				RR_LOG_DEBUG("client session %llu: no request slot free, the next frame waits",
				             (unsigned long long) s->session_id);
				s->slot_wait = true;
				return RR_NET_IO_WANT_WRITE;
			}

			if (!rr_net_budget_reserve(s, s->next, fh.body_len)) {
				s->next->in_use = false;
				rr_net_conn_req_put(s->next);
				s->next = NULL;
				return RR_NET_IO_WANT_WRITE;
			}

			rr_net_budget_unwait(s);
		}

		s->body = rr_alloc(RR_MEM_NET, fh.body_len > 0 ? fh.body_len : 1u);

		if (s->body == NULL) {
			RR_LOG_WARN("cannot read a client frame of %u bytes: out of memory",
			            (unsigned) fh.body_len);
			return RR_NET_IO_CLOSED;
		}

		s->in_body = true;
		s->body_type = fh.type;
		s->body_len = fh.body_len;
		s->body_got = 0;
		s->frame_deadline = now + FRAME_US;
	}

	rr_net_io_t r = read_into(s, s->body, s->body_len, &s->body_got, now, progress);

	if (r != RR_NET_IO_DONE) {
		return r;
	}

	s->in_body = false;
	s->hdr_got = 0;
	return rr_net_frame_check(s->hdr, s->body, s->body_len) == RR_OK ? RR_NET_IO_DONE
	                                                                 : RR_NET_IO_CLOSED;
}

/* A PING gets a PONG with its token and counts as a request. A PONG only counts as a sign of life.
 */
static bool serve_ping(rr_net_client_slot_t *s, uint64_t now)
{
	uint64_t token = 0;
	bool ok = rr_net_ping_decode(s->body, s->body_len, &token) == RR_OK;
	uint8_t type = s->body_type;

	rr_free(s->body);
	s->body = NULL;

	if (!ok || type == RR_NET_FRAME_PONG) {
		return ok;
	}

	uint8_t body[RR_NET_PING_BYTES];

	rr_net_ping_encode(token, body);

	size_t n = rr_net_client_frame_build(s->out.pong, RR_NET_FRAME_PONG, body, sizeof(body));

	rr_net_send_push(&s->out, RR_NET_SEND_PONG, 0, s->out.pong, n);
	s->idle_deadline = now + IDLE_US;
	return true;
}

/* A new frame starts only once the restriction was looked at since it turned on. */
static bool admit_checked(const rr_net_client_slot_t *s)
{
	return s->hdr_got > 0 || s->in_body || s->off_checked || !atomic_load(&s->owner->restricted);
}

/*
 * Reading waits at the limit of requests in flight, while one taken alone is in flight, while the
 * send queue is full, and for the restriction check.
 */
static bool may_read(const rr_net_client_slot_t *s)
{
	if (s->phase != RR_NET_PH_SERVING || !s->established || held(s)) {
		return false;
	}

	return s->in_flight < s->limit && s->fenced == 0 && admit_checked(s) &&
	       !busy(s, RR_NET_SEND_BIT(RR_NET_SEND_PONG)) &&
	       s->out.bytes < s->owner->send_buffer_bytes;
}

/* Say once per stop that the connection reached its limit: an operator sees it sit there. */
static void note_limit(rr_net_client_slot_t *s)
{
	bool at = s->in_flight >= s->limit;

	if (at && !s->at_limit) {
		RR_LOG_DEBUG("client session %llu: %u requests in flight, the next waits",
		             (unsigned long long) s->session_id, (unsigned) s->in_flight);
	}

	s->at_limit = at;
}

/* Read and handle one frame when one is whole. False when the connection must close. */
static bool serve_frame(rr_net_client_slot_t *s, uint64_t now, bool *progress)
{
	rr_net_io_t r = read_frame(s, now, progress);

	if (r == RR_NET_IO_CLOSED) {
		return false;
	}

	if (r != RR_NET_IO_DONE) {
		return true;
	}

	if (s->body_type == RR_NET_FRAME_PING || s->body_type == RR_NET_FRAME_PONG) {
		return serve_ping(s, now);
	}

	rr_net_conn_req_t *req = s->next;
	uint8_t *body = s->body;

	s->next = NULL;
	s->body = NULL;
	ask(s, req, RR_NET_CLIENT_REQ_FRAME, s->body_type, body, s->body_len);
	advance(s, now, progress);
	return true;
}

/* Lend frames from the feeds, one per feed at a time, while the send queue has room. */
static void pull_feeds(rr_net_client_slot_t *s, bool *progress)
{
	const rr_net_client_hooks_t *hk = hooks_of(s);

	/* No pull while one taken alone waits: its reply goes before any frame it causes (rule A). */
	if (s->phase != RR_NET_PH_SERVING || s->fenced > 0 || s->feed_count == 0 || !s->feeds_due) {
		return;
	}

	/* Set again by a wake of a feed key, an answer, or a write that made room. */
	s->feeds_due = false;

	size_t start = s->feed_next;

	for (size_t i = 0; i < s->feed_count && s->out.bytes < s->owner->send_buffer_bytes; i++) {
		size_t at = (start + i) % s->feed_count;
		const uint8_t *frame = NULL;
		size_t len = 0;

		if (busy(s, RR_NET_SEND_FEED_BIT(at)) ||
		    !hk->feed_next(hk->ctx, s->feeds[at], &frame, &len)) {
			continue;
		}

		rr_net_send_push(&s->out, RR_NET_SEND_FEED, (uint8_t) at, frame, len);
		s->feed_next = (at + 1u) % s->feed_count;
		*progress = true;
	}
}

/* Look at the restriction once per change to restricted. */
static void check_admitted(rr_net_client_slot_t *s, uint64_t now)
{
	const rr_net_clients_t *cl = s->owner;

	if (!atomic_load(&cl->restricted)) {
		s->off_checked = false;
		return;
	}

	/* The ADMIT takes the first slot: nothing in flight, being sent or being read. */
	if (s->off_checked || s->head != NULL || s->sending != NULL || s->next != NULL ||
	    busy(s, RR_NET_SEND_BIT(RR_NET_SEND_OWN))) {
		return;
	}

	s->off_checked = true;

	if ((cl->hooks.asks & RR_NET_CLIENT_ASK_ADMIT) == 0) {
		RR_LOG_DEBUG("closing client session %llu: the node does not accept clients",
		             (unsigned long long) s->session_id);
		refuse(s, RR_NET_ERR_NOT_ACCEPTING);
		return;
	}

	ask_admit(s, now);
}

/* After a failed write: handle only whole ACKs already received, since no reply can go out. */
static void drain_step(rr_net_client_slot_t *s, uint64_t now, bool *progress)
{
	if (s->head != NULL) {
		return;
	}

	if (s->drained < DRAIN_FRAMES_MAX && !atomic_load(s->owner->stopping)) {
		rr_net_io_t r = read_frame(s, now, progress);

		if (r == RR_NET_IO_DONE && s->body_type == RR_NET_FRAME_ACK) {
			rr_net_conn_req_t *req = s->next;
			uint8_t *body = s->body;

			s->drained++;
			*progress = true;
			s->next = NULL;
			s->body = NULL;
			ask(s, req, RR_NET_CLIENT_REQ_FRAME, s->body_type, body, s->body_len);
			advance(s, now, progress);
			return;
		}
	}

	RR_LOG_DEBUG("client session %llu: a write failed, %u ACKs read after it were handled",
	             (unsigned long long) s->session_id, s->drained);
	begin_close(s);
}

static void on_write_failed(rr_net_client_slot_t *s)
{
	rr_net_send_clear(&s->out);

	if (s->phase == RR_NET_PH_SERVING && s->established) {
		s->phase = RR_NET_PH_DRAINING;
	} else {
		begin_close(s);
	}
}

/* Send what waits. */
static void flush(rr_net_client_slot_t *s, uint64_t now, bool *progress)
{
	bool moved = false;
	rr_net_io_t want = RR_NET_IO_DONE;

	if (s->out.count == 0 || (s->phase != RR_NET_PH_SERVING && s->phase != RR_NET_PH_FLUSH)) {
		return;
	}

	if (!rr_net_send_flush(&s->out, s->conn, &moved, &want)) {
		on_write_failed(s);
		*progress = true;
		return;
	}

	s->write_blocked_on_read = want == RR_NET_IO_WANT_READ;

	if (moved) {
		/* Room in the queue, or a feed frame went out: its feed may give the next one. */
		s->feeds_due = true;
		s->last_tx_us = now;
		*progress = true;
	}

	if (s->phase == RR_NET_PH_SERVING && !s->established &&
	    !busy(s, RR_NET_SEND_BIT(RR_NET_SEND_OWN))) {
		s->established = true;
		RR_LOG_DEBUG("client session %llu is up", (unsigned long long) s->session_id);
	}
}

/* Ask the event loop only for what the connection can use, so a ready socket never spins. */
static void set_watch(rr_net_client_slot_t *s)
{
	uint32_t want = 0;

	if (!s->registered) {
		return;
	}

	if (may_read(s) || s->write_blocked_on_read) {
		want |= RR_EVLOOP_READ;
	}

	if ((s->out.count > 0 && !s->write_blocked_on_read) || s->read_blocked_on_write) {
		want |= RR_EVLOOP_WRITE;
	}

	if (want == s->watch) {
		return;
	}

	rr_status_t st = rr_evloop_modify(&s->loop->ev, &s->conn->sock, want, s);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot watch client session %llu, status %d",
		             (unsigned long long) s->session_id, (int) st);
		begin_close(s);
		return;
	}

	s->watch = want;
}

/* One round of work. Sets *progress when anything moved. */
static void round_of(rr_net_client_slot_t *s, uint64_t now, bool *progress)
{
	rr_net_client_phase_t was = s->phase;

	flush(s, now, progress);
	advance(s, now, progress);

	switch (s->phase) {
		case RR_NET_PH_SERVING:
			check_admitted(s, now);

			if (may_read(s) && !serve_frame(s, now, progress)) {
				begin_close(s);
			}

			note_limit(s);

			pull_feeds(s, progress);
			break;
		case RR_NET_PH_DRAINING:
			drain_step(s, now, progress);
			break;
		case RR_NET_PH_FLUSH:
			if (s->out.count == 0) {
				begin_close(s);
			}

			break;
		case RR_NET_PH_CLOSING:
			close_step(s, now, progress);
			break;
		default:
			break;
	}

	*progress = *progress || s->phase != was;
}

void rr_net_client_run(rr_net_client_slot_t *s, uint64_t now)
{
	if (s->phase == RR_NET_PH_DONE) {
		return;
	}

	uint32_t events = s->events;

	s->events = 0;
	s->again = false;

	if (s->phase == RR_NET_PH_NEW) {
		start(s, now);
	}

	/* Linux reports a hangup with no interest: take the socket out, or the loop spins on it. */
	if ((events & RR_EVLOOP_HANGUP) != 0 && s->head != NULL) {
		s->peer_gone = true;
		unwatch(s);
	}

	/* A write that waits fails now. Before SSL_write fails: after that TLS reads nothing more. */
	if ((events & RR_EVLOOP_HANGUP) != 0 && s->head == NULL && s->out.count > 0 &&
	    s->phase == RR_NET_PH_SERVING) {
		on_write_failed(s);
	}

	/* The answers are taken in order by the rounds below. */
	s->got_completion = false;

	for (unsigned turn = 0; s->phase != RR_NET_PH_DONE; turn++) {
		bool progress = false;

		if (turn == TURN_MAX) {
			s->again = true;
			s->loop->any_again = true;
			break;
		}

		round_of(s, now, &progress);

		if (!progress) {
			break;
		}
	}

	if (s->phase == RR_NET_PH_DONE) {
		return;
	}

	if (s->out.count == 0) {
		s->last_tx_us = now;
	}

	set_watch(s);
}

/*
 * Ping a connection that was silent for the keepalive time. Close it when it stayed silent for
 * three times that. False when the connection is over.
 */
static bool keepalive(rr_net_client_slot_t *s, uint64_t now)
{
	uint32_t keepalive_ms = atomic_load(&s->owner->keepalive_ms);
	uint64_t span = (uint64_t) keepalive_ms * 1000ull;
	uint64_t quiet_since = s->last_rx_us > s->last_ping_us ? s->last_rx_us : s->last_ping_us;

	if (span == 0) {
		return true;
	}

	if (now - s->last_rx_us > 3ull * span) {
		RR_LOG_DEBUG("closing a client connection: no sign of life (client_keepalive_ms = %u)",
		             (unsigned) keepalive_ms);
		return false;
	}

	if (now - quiet_since < span || busy(s, RR_NET_SEND_BIT(RR_NET_SEND_PING))) {
		return true;
	}

	uint8_t body[RR_NET_PING_BYTES];

	rr_net_ping_encode(++s->ping_token, body);
	s->last_ping_us = now;

	size_t n = rr_net_client_frame_build(s->out.ping, RR_NET_FRAME_PING, body, sizeof(body));

	rr_net_send_push(&s->out, RR_NET_SEND_PING, 0, s->out.ping, n);
	return true;
}

void rr_net_client_sweep(rr_net_client_slot_t *s, uint64_t now)
{
	const rr_net_clients_t *cl = s->owner;

	if (s->phase == RR_NET_PH_SERVING && s->head == NULL) {
		if ((s->hdr_got > 0 || s->in_body) && !held(s) && now > s->frame_deadline) {
			RR_LOG_DEBUG("closing client session %llu: a frame did not finish in time",
			             (unsigned long long) s->session_id);
			begin_close(s);
		} else if (s->feed_count == 0 && s->out.count == 0 && now > s->idle_deadline) {
			RR_LOG_DEBUG("closing client session %llu: no request for too long",
			             (unsigned long long) s->session_id);
			begin_close(s);
		} else if (s->established && !keepalive(s, now)) {
			begin_close(s);
		}
	}

	if (s->phase <= RR_NET_PH_FLUSH && s->out.count > 0 &&
	    now - s->last_tx_us >= cl->send_stall_us) {
		RR_LOG_DEBUG("closing client session %llu: it took no byte for too long "
		             "(client_send_stall_ms = %llu)",
		             (unsigned long long) s->session_id,
		             (unsigned long long) (cl->send_stall_us / 1000u));
		begin_close(s);
	}

	rr_net_client_run(s, now);
}

void rr_net_client_stop(rr_net_client_slot_t *s, uint64_t now)
{
	if (s->phase == RR_NET_PH_DONE) {
		return;
	}

	if (s->phase == RR_NET_PH_NEW) {
		finish(s);
		return;
	}

	begin_close(s);
	rr_net_client_run(s, now);
}
