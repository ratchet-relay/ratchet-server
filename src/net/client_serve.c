/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "net_client_internal.h"
#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/frame.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/wakeup.h"

/* How often a waiting client thread looks at the stop flag. */
#define POLL_MS 100u

/* A client with no request for this long is closed. */
#define IDLE_US (300ull * 1000000ull)

/* Once a frame has started, its body and every reply must finish in this time. */
#define FRAME_US (10ull * 1000000ull)

/* A guess: caps the ACKs handled after a failed write, so a live client cannot hold the thread. */
#define DRAIN_FRAMES_MAX 64u

typedef struct client {
	rr_net_clients_t *cl;
	rr_net_conn_t *c;
	bool *write_failed; /* set by the first write that fails */
} client_t;

static bool deadline_after(uint64_t span_us, uint64_t *deadline)
{
	uint64_t now = 0;

	if (rr_clock_monotonic_us(&now) != RR_OK) {
		return false;
	}

	*deadline = now + span_us;
	return true;
}

/* Wait for the socket. False when the connection is gone, the node stops or the time is up. */
static bool wait_socket(const client_t *k, rr_net_io_t why, uint64_t deadline)
{
	rr_wait_result_t res;
	uint64_t now = 0;

	if (atomic_load(k->cl->stopping) || rr_clock_monotonic_us(&now) != RR_OK || now > deadline) {
		return false;
	}

	if (rr_socket_wait(&k->c->sock, NULL, why == RR_NET_IO_WANT_READ, why == RR_NET_IO_WANT_WRITE,
	                   POLL_MS, &res) != RR_OK) {
		return false;
	}

	return !(res.hangup && !res.readable);
}

static bool read_exact(const client_t *k, uint8_t *buf, size_t len, uint64_t deadline)
{
	size_t got = 0;

	while (got < len) {
		size_t n = 0;
		rr_net_io_t r = rr_net_conn_read(k->c, buf + got, len - got, &n);

		if (r == RR_NET_IO_DONE) {
			got += n;
		} else if (r == RR_NET_IO_CLOSED || !wait_socket(k, r, deadline)) {
			return false;
		}
	}

	return true;
}

static bool write_all(const client_t *k, const uint8_t *buf, size_t len)
{
	uint64_t deadline = 0;
	size_t sent = 0;

	if (!deadline_after(FRAME_US, &deadline)) {
		return false;
	}

	while (sent < len) {
		size_t n = 0;
		rr_net_io_t r = rr_net_conn_write(k->c, buf + sent, len - sent, &n);

		if (r == RR_NET_IO_DONE) {
			sent += n;
		} else if (r == RR_NET_IO_CLOSED || !wait_socket(k, r, deadline)) {
			*k->write_failed = true;
			return false;
		}
	}

	return true;
}

/* A body above the reply array: the header and the body go out as two writes. */
static bool send_big_frame(const client_t *k, uint8_t type, const uint8_t *body, size_t len)
{
	uint8_t hdr[RR_NET_FRAME_HEADER_BYTES];

	if (len > RR_NET_CLIENT_BODY_MAX) {
		return false;
	}

	rr_net_frame_header_encode(hdr, type, body, (uint32_t) len);
	return write_all(k, hdr, sizeof(hdr)) && write_all(k, body, len);
}

static bool send_frame(const client_t *k, uint8_t type, const uint8_t *body, size_t len)
{
	uint8_t frame[RR_NET_FRAME_HEADER_BYTES + RR_NET_CLIENT_REPLY_MAX];

	if (len > RR_NET_CLIENT_REPLY_MAX) {
		return false;
	}

	size_t n = rr_net_client_frame_build(frame, type, body, len);

	return write_all(k, frame, n);
}

static bool send_error(const client_t *k, uint16_t code)
{
	uint8_t body[RR_NET_ERROR_BYTES];
	rr_net_error_t e = {0, code};

	rr_net_error_encode(&e, body);
	return send_frame(k, RR_NET_FRAME_ERROR, body, sizeof(body));
}

static bool send_hello(const client_t *k, const rr_net_client_slot_t *s)
{
	uint8_t body[RR_NET_SERVER_HELLO_BYTES];
	const rr_net_client_hooks_t *hk = &k->cl->hooks;
	rr_net_server_hello_t h = {RR_NET_CLIENT_VERSION,
	                           0,
	                           s->session_id,
	                           hk->max_message_bytes,
	                           RR_NET_CLIENT_BODY_MAX,
	                           atomic_load(&k->cl->txn_max_bytes),
	                           atomic_load(&k->cl->txn_max_messages),
	                           atomic_load(&k->cl->txn_timeout_ms)};

	rr_net_server_hello_encode(&h, body);
	return send_frame(k, RR_NET_FRAME_SERVER_HELLO, body, sizeof(body));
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
			return true;
		default:
			return false;
	}
}

/* Read the body into a buffer of its own size: most frames are small and a message can be 8 MB. */
static uint8_t *read_body_until(const client_t *k, const uint8_t *hdr, uint32_t len,
                                uint64_t deadline)
{
	uint8_t *body = rr_alloc(RR_MEM_NET, len > 0 ? len : 1u);

	if (body == NULL) {
		RR_LOG_WARN("cannot read a client frame of %u bytes: out of memory", (unsigned) len);
		return NULL;
	}

	if (!read_exact(k, body, len, deadline) || rr_net_frame_check(hdr, body, len) != RR_OK) {
		rr_free(body);
		return NULL;
	}

	return body;
}

static uint8_t *read_body(const client_t *k, const uint8_t *hdr, uint32_t len)
{
	uint64_t deadline = 0;

	return deadline_after(FRAME_US, &deadline) ? read_body_until(k, hdr, len, deadline) : NULL;
}

/* How often a connection with feeds looks at them when no wake-up comes. A backstop only. */
#define FEED_POLL_MS 100u

/* The state of one connection that the loop keeps between steps. */
typedef struct conn_state {
	uint8_t hdr[RR_NET_FRAME_HEADER_BYTES];
	size_t hdr_got;
	uint64_t hdr_deadline;  /* a started header must finish by then */
	uint64_t idle_deadline; /* a connection with no feed and no request by then is closed */
	uint64_t last_rx_us;    /* the last time that a byte came in */
	uint64_t last_ping_us;  /* the last PING that this node sent, 0 for none */
	uint64_t ping_token;
	void *feeds[RR_NET_CLIENT_FEEDS_MAX];
	size_t feed_count;
	size_t feed_next; /* where the next round of polling starts */
	rr_wakeup_t wake; /* registered with the clients while wake_on is set */
	bool wake_on;
	bool off_checked; /* restricted is set and this connection was checked since */
	bool req_lost;    /* a pending request was not waited for: req must never be freed */
	rr_net_conn_req_t *req;
} conn_state_t;

/* Register a wake-up when the first feed opens. Without one the loop polls the feeds. */
static void wake_enable(const client_t *k, conn_state_t *st)
{
	if (st->wake_on || rr_wakeup_create(&st->wake) != RR_OK) {
		return;
	}

	if (rr_net_clients_wake_add(k->cl, &st->wake) != RR_OK) {
		rr_wakeup_destroy(&st->wake);
		return;
	}

	st->wake_on = true;
}

static void wake_disable(const client_t *k, conn_state_t *st)
{
	if (st->wake_on) {
		rr_net_clients_wake_remove(k->cl, &st->wake);
		rr_wakeup_destroy(&st->wake);
		st->wake_on = false;
	}
}

/* A PING gets a PONG with its token and counts as a request. A PONG only counts as a sign of life.
 */
static bool serve_ping(const client_t *k, conn_state_t *st, const rr_net_frame_header_t *fh)
{
	uint8_t *body = read_body(k, st->hdr, fh->body_len);
	uint64_t token = 0;
	bool ok = body != NULL && rr_net_ping_decode(body, fh->body_len, &token) == RR_OK;

	rr_free(body);

	if (!ok) {
		return false;
	}

	if (fh->type == RR_NET_FRAME_PONG) {
		return true;
	}

	uint8_t out[RR_NET_PING_BYTES];

	rr_net_ping_encode(token, out);
	return send_frame(k, RR_NET_FRAME_PONG, out, sizeof(out)) &&
	       deadline_after(IDLE_US, &st->idle_deadline);
}

/*
 * Let the server answer a request in the slot of the connection, and wait when it is pending. The
 * reply is in the slot after it. Frees the body. False when the wait failed: the slot is lost.
 */
static bool run_request(const client_t *k, const rr_net_client_slot_t *s, conn_state_t *st,
                        uint8_t type, uint8_t *body, uint32_t len)
{
	rr_net_client_req_t *req = &st->req->pub;

	req->type = type;
	req->body = body;
	req->len = len;
	memset(&req->reply, 0, sizeof(req->reply));

	if (k->cl->hooks.handle(k->cl->hooks.ctx, s->session_id, s->principal, req) ==
	        RR_NET_CLIENT_PENDING &&
	    !rr_net_conn_req_wait(st->req)) {
		RR_LOG_ERROR("client session %llu cannot wait for its answer: the lock failed",
		             (unsigned long long) s->session_id);
		st->req_lost = true;
		return false;
	}

	req->body = NULL;
	rr_free(body);
	return true;
}

/* One request whose header is read: read the body, check it, let the server answer, send it. */
static bool serve_request(const client_t *k, const rr_net_client_slot_t *s, conn_state_t *st)
{
	rr_net_frame_header_t fh;

	if (rr_net_frame_header_decode(st->hdr, &fh) == RR_OK &&
	    (fh.type == RR_NET_FRAME_PING || fh.type == RR_NET_FRAME_PONG)) {
		return serve_ping(k, st, &fh);
	}

	/* Any frame that is not a request of this version ends the connection. */
	if (rr_net_frame_header_decode(st->hdr, &fh) != RR_OK || !is_request(fh.type)) {
		RR_LOG_DEBUG("closing client session %llu: unexpected frame",
		             (unsigned long long) s->session_id);
		return false;
	}

	uint8_t *body = read_body(k, st->hdr, fh.body_len);

	if (body == NULL) {
		return false;
	}

	if (!run_request(k, s, st, fh.type, body, fh.body_len)) {
		return false;
	}

	rr_net_client_reply_t *reply = &st->req->pub.reply;

	if (reply->end) {
		RR_LOG_DEBUG("closing client session %llu: the outcome of its request is not known here",
		             (unsigned long long) s->session_id);
		rr_free(reply->big);
		reply->big = NULL;
		return false;
	}

	if (reply->feed != NULL) {
		if (st->feed_count < RR_NET_CLIENT_FEEDS_MAX && k->cl->hooks.feed_release != NULL) {
			st->feeds[st->feed_count++] = reply->feed;
			wake_enable(k, st);
		} else if (k->cl->hooks.feed_release != NULL) {
			k->cl->hooks.feed_release(k->cl->hooks.ctx, reply->feed);
		}
	}

	bool sent = reply->type == 0 ||
	            (reply->big != NULL ? send_big_frame(k, reply->type, reply->big, reply->len)
	                                : send_frame(k, reply->type, reply->body, reply->len));

	rr_free(reply->big);
	reply->big = NULL;
	return sent;
}

/* Read what the client has sent. Handles one whole request when its header is complete. */
static bool intake(const client_t *k, const rr_net_client_slot_t *s, conn_state_t *st,
                   bool *progress)
{
	size_t n = 0;
	uint64_t now = 0;
	rr_net_io_t r =
	    rr_net_conn_read(k->c, st->hdr + st->hdr_got, sizeof(st->hdr) - st->hdr_got, &n);

	if (r == RR_NET_IO_CLOSED || rr_clock_monotonic_us(&now) != RR_OK) {
		return false;
	}

	if (r == RR_NET_IO_DONE && n > 0) {
		st->last_rx_us = now;

		if (st->hdr_got == 0) {
			st->hdr_deadline = now + FRAME_US;
		}

		st->hdr_got += n;
		*progress = true;
	}

	if (st->hdr_got < sizeof(st->hdr)) {
		return st->hdr_got == 0 || now <= st->hdr_deadline;
	}

	st->hdr_got = 0;

	if (!serve_request(k, s, st) || rr_clock_monotonic_us(&now) != RR_OK) {
		return false;
	}

	st->idle_deadline = now + IDLE_US;
	return true;
}

/* Send one frame from the next feed that has one. A write that fails ends the connection. */
static bool push_feeds(const client_t *k, conn_state_t *st, bool *progress)
{
	const rr_net_client_hooks_t *hk = &k->cl->hooks;

	for (size_t i = 0; i < st->feed_count; i++) {
		size_t at = (st->feed_next + i) % st->feed_count;
		const uint8_t *frame = NULL;
		size_t len = 0;

		if (hk->feed_next(hk->ctx, st->feeds[at], &frame, &len)) {
			st->feed_next = (at + 1u) % st->feed_count;
			*progress = true;
			return write_all(k, frame, len);
		}
	}

	return true;
}

/*
 * Ping a connection that was silent for the keepalive time. Close it when it stayed silent for
 * three times that. False when the connection is over.
 */
static bool keepalive(const client_t *k, conn_state_t *st, uint64_t now)
{
	uint32_t keepalive_ms = atomic_load(&k->cl->keepalive_ms);
	uint64_t span = (uint64_t) keepalive_ms * 1000ull;
	uint64_t quiet_since = st->last_rx_us > st->last_ping_us ? st->last_rx_us : st->last_ping_us;

	if (span == 0) {
		return true;
	}

	if (now - st->last_rx_us > 3ull * span) {
		RR_LOG_DEBUG("closing a client connection: no sign of life (client_keepalive_ms = %u)",
		             (unsigned) keepalive_ms);
		return false;
	}

	if (now - quiet_since < span) {
		return true;
	}

	uint8_t body[RR_NET_PING_BYTES];

	rr_net_ping_encode(++st->ping_token, body);
	st->last_ping_us = now;
	return send_frame(k, RR_NET_FRAME_PING, body, sizeof(body));
}

static void release_feeds(const client_t *k, conn_state_t *st)
{
	for (size_t i = 0; i < st->feed_count; i++) {
		k->cl->hooks.feed_release(k->cl->hooks.ctx, st->feeds[i]);
	}

	st->feed_count = 0;
}

/* True when the connection may stay: no restriction, or the principal is let in by admit. */
static bool admitted(const client_t *k, const rr_net_client_slot_t *s)
{
	if (!atomic_load(&k->cl->restricted)) {
		return true;
	}

	return k->cl->hooks.admit != NULL && k->cl->hooks.admit(k->cl->hooks.ctx, s->principal);
}

/* Look at the restriction once per change to restricted. False when the connection must close. */
static bool still_admitted(const client_t *k, const rr_net_client_slot_t *s, conn_state_t *st)
{
	if (!atomic_load(&k->cl->restricted)) {
		st->off_checked = false;
		return true;
	}

	if (st->off_checked) {
		return true;
	}

	st->off_checked = true;

	if (admitted(k, s)) {
		return true;
	}

	RR_LOG_DEBUG("closing client session %llu: the node does not accept clients",
	             (unsigned long long) s->session_id);

	bool sent = send_error(k, RR_NET_ERR_NOT_ACCEPTING);

	RR_UNUSED(sent);
	return false;
}

/* After a failed write: handle only whole ACKs already received, since no reply can go out. */
static void drain_acks(const client_t *k, const rr_net_client_slot_t *s, conn_state_t *st)
{
	unsigned handled = 0;

	while (handled < DRAIN_FRAMES_MAX && !atomic_load(k->cl->stopping)) {
		rr_net_frame_header_t fh;

		if (!read_exact(k, st->hdr + st->hdr_got, sizeof(st->hdr) - st->hdr_got, 0) ||
		    rr_net_frame_header_decode(st->hdr, &fh) != RR_OK || fh.type != RR_NET_FRAME_ACK) {
			break;
		}

		st->hdr_got = 0;

		uint8_t *body = read_body_until(k, st->hdr, fh.body_len, 0);

		if (body == NULL) {
			break;
		}

		if (!run_request(k, s, st, fh.type, body, fh.body_len)) {
			break;
		}

		rr_net_client_reply_t *reply = &st->req->pub.reply;

		rr_free(reply->big);
		reply->big = NULL;

		if (reply->feed != NULL && k->cl->hooks.feed_release != NULL) {
			k->cl->hooks.feed_release(k->cl->hooks.ctx, reply->feed);
		}

		handled++;
	}

	RR_LOG_DEBUG("client session %llu: a write failed, %u ACKs read after it were handled",
	             (unsigned long long) s->session_id, handled);
}

/* One connection. Reads requests, answers them and pushes feed frames until it ends. */
static void serve_loop(const client_t *k, const rr_net_client_slot_t *s)
{
	conn_state_t st;
	uint64_t now = 0;

	memset(&st, 0, sizeof(st));
	st.req = rr_net_conn_req_create(k->cl->hooks.req_bytes);

	if (st.req == NULL) {
		RR_LOG_WARN("closing client session %llu: no memory for its request",
		            (unsigned long long) s->session_id);
		return;
	}

	if (!deadline_after(IDLE_US, &st.idle_deadline) || !deadline_after(0, &st.last_rx_us)) {
		rr_net_conn_req_destroy(st.req);
		return;
	}

	while (!atomic_load(k->cl->stopping)) {
		bool progress = false;
		rr_wait_result_t res;

		if (!still_admitted(k, s, &st) || !intake(k, s, &st, &progress) ||
		    !push_feeds(k, &st, &progress)) {
			break;
		}

		if (rr_clock_monotonic_us(&now) != RR_OK || !keepalive(k, &st, now)) {
			break;
		}

		if (progress) {
			continue;
		}

		if (st.feed_count == 0 && now > st.idle_deadline) {
			break;
		}

		if (rr_socket_wait(&k->c->sock, st.wake_on ? &st.wake : NULL, true, false,
		                   st.feed_count > 0 ? FEED_POLL_MS : POLL_MS, &res) != RR_OK ||
		    (res.hangup && !res.readable)) {
			break;
		}

		if (res.woken) {
			rr_wakeup_drain(&st.wake);
		}
	}

	if (*k->write_failed && !st.req_lost) {
		drain_acks(k, s, &st);
	}

	wake_disable(k, &st);
	release_feeds(k, &st);

	if (!st.req_lost) {
		rr_net_conn_req_destroy(st.req);
	}
}

/* Returns true when the session started. */
static bool serve(rr_net_clients_t *cl, rr_net_client_slot_t *s)
{
	bool write_failed = false;
	client_t k = {cl, s->conn, &write_failed};
	bool established = false;

	if (s->hello.version != RR_NET_CLIENT_VERSION) {
		RR_LOG_DEBUG("client session %llu asks for protocol version %u, this node speaks %u",
		             (unsigned long long) s->session_id, (unsigned) s->hello.version,
		             (unsigned) RR_NET_CLIENT_VERSION);
		bool sent = send_error(&k, RR_NET_ERR_BAD_REQUEST);

		RR_UNUSED(sent);
	} else if (atomic_load(&cl->refusing)) {
		RR_LOG_DEBUG("refused client session %llu: the node is stopping",
		             (unsigned long long) s->session_id);

		bool sent = send_error(&k, RR_NET_ERR_STOPPING);

		RR_UNUSED(sent);
	} else if (!admitted(&k, s)) {
		bool sent = send_error(&k, RR_NET_ERR_NOT_ACCEPTING);

		RR_UNUSED(sent);
	} else if (!rr_net_clients_claim(cl, s)) {
		RR_LOG_DEBUG("refused client session %llu: no free connection for its class",
		             (unsigned long long) s->session_id);

		bool sent = send_error(&k, RR_NET_ERR_TOO_MANY_CONNECTIONS);

		RR_UNUSED(sent);
	} else if (send_hello(&k, s)) {
		established = true;
		RR_LOG_DEBUG("client session %llu is up", (unsigned long long) s->session_id);
		serve_loop(&k, s);

		if (cl->hooks.closed != NULL) {
			cl->hooks.closed(cl->hooks.ctx, s->session_id);
		}

		RR_LOG_DEBUG("client session %llu is down", (unsigned long long) s->session_id);
	}

	return established;
}

void *rr_net_client_main(void *arg)
{
	rr_net_client_slot_t *s = arg;

	bool established = serve(s->owner, s);

	if (rr_hooks_active()) {
		rr_ext_disconnect_event_t ev = {0};

		ev.established = established ? 1u : 0u;
		ev.session_id = s->session_id;
		ev.principal_hash = s->principal_hash;
		ev.principal = s->principal;
		ev.start_us = s->start_us;
		rr_hooks_on_disconnect(&ev);
	}

	rr_net_clients_release(s->owner, s);
	rr_net_conn_free(s->conn);
	s->conn = NULL;
	atomic_store(&s->done, true);
	return NULL;
}
