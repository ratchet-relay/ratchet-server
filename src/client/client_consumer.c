/* SPDX-License-Identifier: Apache-2.0 */

#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "client_consumer_internal.h"
#include "client_header_internal.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/frame.h"
#include "ratchet/platform/clock.h"

/* An address the consumer can dial: the node that served last, the node of opts or a listed one. */
typedef struct addr {
	uint16_t port;
	char host[RRC_NODE_HOST_MAX + 1];
} addr_t;

struct rrc_consumer {
	rrc_conn_t *conn;
	rrci_buf_t buf;
	rrci_message_t *views;
	rrci_batch_t batch;     /* the last batch that next gave; its messages are views */
	uint64_t range_first;   /* first sequence delivered on this subscribe and generation */
	uint64_t range_last;    /* last one of them; 0 when none was delivered */
	uint64_t delivered_max; /* the highest sequence ever delivered */
	uint32_t views_held;    /* the entries views has room for */
	uint32_t view_cap;      /* the batch size the server granted */
	uint32_t subscription_id;
	uint32_t generation;
	uint32_t skipped_generation; /* the newest generation of a batch that a seek read past */
	uint32_t batch_max_messages;
	uint32_t batch_max_bytes;
	uint32_t keepalive_ms;
	uint64_t ping_us;       /* when next last sent a PING */
	uint64_t first_ping_us; /* the first PING since the last frame */
	uint64_t ping_token;
	size_t round_start; /* where the next round starts in the order of round_addr */
	rrci_addr_t *nodes;
	size_t node_count;
	int skipped;  /* a seek read past a batch that the server counts as sent */
	int stopping; /* the node that served last pushed STOPPING: the next round leaves it out */
	int server_error;
	int ended;
	int reconnects;
	addr_t served;
	addr_t home;
	char topic[RR_NET_TOPIC_NAME_BYTES + 1];
	char name[RRC_SUB_NAME_MAX + 1];
};

#define KEEPALIVE_MS_DEFAULT 30000u
#define DEAD_KEEPALIVES 3u

_Static_assert(RRC_SUB_NAME_MAX == RR_NET_SUB_NAME_BYTES, "subscription name limit");
_Static_assert(RRC_BATCH_MESSAGES_MAX == RR_NET_BATCH_COUNT_MAX, "batch count limit");
_Static_assert(RRC_NODE_HOST_MAX == RR_NET_HOST_MAX, "a redirect host fits an address");
_Static_assert(RRC_SEEK_SEQUENCE == RR_NET_SEEK_SEQUENCE, "seek kind");
_Static_assert(RRC_SEEK_EARLIEST == RR_NET_SEEK_EARLIEST, "seek kind");
_Static_assert(RRC_SEEK_LATEST == RR_NET_SEEK_LATEST, "seek kind");
_Static_assert(RRC_SEEK_TIME == RR_NET_SEEK_TIME, "seek kind");
_Static_assert((int) RRC_SRV_STANDBY == (int) RR_NET_ERR_STANDBY, "standby code");
_Static_assert(RRC_START_RESUME == RR_NET_START_RESUME &&
                   RRC_START_EARLIEST == RR_NET_START_EARLIEST &&
                   RRC_START_LATEST == RR_NET_START_LATEST,
               "start");

static int name_valid(const char *s, size_t max)
{
	return s != NULL && s[0] != '\0' && strlen(s) <= max;
}

/* The codes after which the same subscribe can never work again. */
static int ends_for_good(int code)
{
	return code == RRC_SRV_TOPIC_DELETED || code == RRC_SRV_UNKNOWN_TOPIC ||
	       code == RRC_SRV_DENIED || code == RRC_SRV_CURSOR_BEHIND_RETENTION ||
	       code == RRC_SRV_BAD_REQUEST;
}

static void addr_set(addr_t *a, const char *host, uint16_t port)
{
	snprintf(a->host, sizeof(a->host), "%s", host);
	a->port = port;
}

/* Room for a batch of the granted size. The views of the last batch are not kept. */
static rrc_status_t views_fit(rrc_consumer_t *c, uint32_t count)
{
	if (count <= c->views_held) {
		return RRC_OK;
	}

	rrci_message_t *views = rr_alloc(RR_MEM_CLIENT, (size_t) count * sizeof(rrci_message_t));

	if (views == NULL) {
		return RRC_ERR_NOMEM;
	}

	rr_free(c->views);
	c->views = views;
	c->views_held = count;
	return RRC_OK;
}

/* Subscribe on the connection: one SUBSCRIBE, its refusal returned as it is. */
static rrc_status_t subscribe(rrc_consumer_t *c, uint8_t start)
{
	rrc_conn_t *conn = c->conn;
	rr_net_subscribe_t m;
	rr_net_subscribe_ok_t ok;
	uint8_t body[RR_NET_SUBSCRIBE_FIXED + 2u * RR_NET_TOPIC_NAME_BYTES];
	uint8_t reply[RRC_REPLY_MAX];
	size_t len = 0;
	size_t rlen = 0;

	memset(&m, 0, sizeof(m));
	m.form = RR_NET_SUB_BATCH;
	m.start = start;
	m.batch_max_messages = c->batch_max_messages;
	m.batch_max_bytes = c->batch_max_bytes;
	snprintf(m.name, sizeof(m.name), "%s", c->name);
	snprintf(m.topic, sizeof(m.topic), "%s", c->topic);

	m.request_id = conn->next_id++;

	if (rr_net_subscribe_encode(&m, body, &len) != RR_OK) {
		return RRC_ERR_ARG;
	}

	rrc_status_t rc = rrci_request(conn, RR_NET_FRAME_SUBSCRIBE, body, len,
	                               RR_NET_FRAME_SUBSCRIBE_OK, reply, sizeof(reply), &rlen);

	if (rc != RRC_OK) {
		return rc;
	}

	if (rr_net_subscribe_ok_decode(reply, rlen, &ok) != RR_OK || ok.batch_max_messages == 0 ||
	    ok.batch_max_messages > RR_NET_BATCH_COUNT_MAX) {
		return RRC_ERR_PROTOCOL;
	}

	rc = views_fit(c, ok.batch_max_messages);

	if (rc != RRC_OK) {
		return rc;
	}

	c->subscription_id = ok.subscription_id;
	c->generation = ok.generation;
	c->view_cap = ok.batch_max_messages;
	c->skipped = 0;
	c->range_first = 0;
	c->range_last = 0;
	addr_set(&c->served, conn->host, conn->port);
	return RRC_OK;
}

void rrc_consumer_close(rrc_consumer_t *c)
{
	if (c == NULL) {
		return;
	}

	rrc_close(c->conn);
	rrci_buf_free(&c->buf);
	rr_free(c->views);
	rr_free(c->nodes);
	rr_free(c);
}

/* Keep what a reconnect needs: the consumer's conn forgets the node of opts after a redirect. */
static rrc_status_t keep_options(rrc_consumer_t *c, const rrc_options_t *opts, const char *topic,
                                 const char *name, const rrc_consumer_options_t *copts)
{
	snprintf(c->topic, sizeof(c->topic), "%s", topic);
	snprintf(c->name, sizeof(c->name), "%s", name);
	c->keepalive_ms = KEEPALIVE_MS_DEFAULT;

	if (opts != NULL && opts->host != NULL) {
		addr_set(&c->home, opts->host, opts->port);
	}

	if (copts == NULL) {
		return RRC_OK;
	}

	c->batch_max_messages = copts->batch_max_messages;
	c->batch_max_bytes = copts->batch_max_bytes;

	if (copts->keepalive_ms != 0) {
		c->keepalive_ms = copts->keepalive_ms;
	}

	if (copts->node_count != 0) {
		size_t n = copts->node_count;

		c->nodes = rr_alloc(RR_MEM_CLIENT, n * sizeof(rrci_addr_t));

		if (c->nodes == NULL) {
			return RRC_ERR_NOMEM;
		}

		memcpy(c->nodes, copts->nodes, n * sizeof(rrci_addr_t));
		c->node_count = n;
	}

	return RRC_OK;
}

rrc_status_t rrc_consumer_open(const rrc_options_t *opts, const char *topic, const char *name,
                               const rrc_consumer_options_t *copts, rrc_consumer_t **out,
                               int *server_error)
{
	if (server_error != NULL) {
		*server_error = RRC_SRV_NONE;
	}

	/* The server picks the node that serves a consumer: one that cannot follow never subscribes. */
	if (out == NULL || !name_valid(topic, RR_NET_TOPIC_NAME_BYTES) ||
	    !name_valid(name, RRC_SUB_NAME_MAX) || (opts != NULL && opts->max_redirects == 0)) {
		return RRC_ERR_ARG;
	}

	rrc_consumer_t *c = RR_NEW(RR_MEM_CLIENT, rrc_consumer_t);

	if (c == NULL) {
		return RRC_ERR_NOMEM;
	}

	rrc_status_t rc = keep_options(c, opts, topic, name, copts);

	if (rc == RRC_OK) {
		rc = rrc_connect_ex(opts, &c->conn, server_error, NULL);
	}

	if (rc == RRC_OK) {
		rc = subscribe(c, copts != NULL ? (uint8_t) copts->start : RR_NET_START_RESUME);

		if (rc == RRC_ERR_SERVER && server_error != NULL) {
			*server_error = c->conn->server_error;
		}
	}

	if (rc != RRC_OK) {
		rrc_consumer_close(c);
		return rc;
	}

	*out = c;
	return RRC_OK;
}

/* Older, by a compare that survives the wrap of the 32-bit generation. */
static int generation_older(uint32_t a, uint32_t b)
{
	return (int32_t) (a - b) < 0;
}

/* Turn the BATCH in the buffer into message views, the consumer's batch. */
static rrc_status_t fill(rrc_consumer_t *c, const rr_net_batch_t *b, rr_net_batch_iter_t *it)
{
	if (b->count > c->view_cap) {
		return RRC_ERR_PROTOCOL;
	}

	uint64_t last = 0;

	for (uint32_t i = 0; i < b->count; i++) {
		rr_net_batch_entry_t e;
		rrci_message_t *v = &c->views[i];
		rrc_message_t *m = &v->pub;

		if (rr_net_batch_next(it, &e) != RR_OK ||
		    (i == 0 ? e.sequence != b->first_sequence : e.sequence <= last)) {
			return RRC_ERR_PROTOCOL;
		}

		last = e.sequence;
		m->sequence = e.sequence;
		m->commit_time_us = e.commit_time_us;
		m->payload_tag = e.rec.payload_tag;
		memcpy(m->message_id, e.rec.idem_key, sizeof(m->message_id));
		m->key = e.rec.key_len != 0 ? e.rec.key : NULL;
		m->key_len = e.rec.key_len;
		m->value = e.rec.value_len != 0 ? e.rec.value : NULL;
		m->value_len = e.rec.value_len;
		v->headers = e.rec.hdr_block;
		v->headers_len = e.rec.hdr_block_len;
		m->header_count = rr_get_le16(e.rec.hdr_block);
		m->redelivered = (e.flags & RR_NET_DELIVER_REDELIVERED) != 0 ? 1 : 0;
		m->txn_first = (e.flags & RR_NET_DELIVER_TXN_FIRST) != 0 ? 1 : 0;
		m->txn_last = (e.flags & RR_NET_DELIVER_TXN_LAST) != 0 ? 1 : 0;
	}

	if (rr_net_batch_finish(it) != RR_OK) {
		return RRC_ERR_PROTOCOL;
	}

	if (b->count != 0) {
		c->range_first = c->range_last == 0 ? b->first_sequence : c->range_first;
		c->range_last = last;
		c->delivered_max = last > c->delivered_max ? last : c->delivered_max;
	}

	c->batch.views = c->views;
	c->batch.pub.count = b->count;
	c->batch.pub.first_sequence = b->count != 0 ? b->first_sequence : 0;
	c->batch.pub.last_sequence = last;
	return RRC_OK;
}

const rrc_message_t *rrc_batch_message(const rrc_batch_t *batch, size_t i)
{
	if (batch == NULL || i >= batch->count) {
		return NULL;
	}

	return &((const rrci_batch_t *) batch)->views[i].pub;
}

/* An ERROR that the server pushed: it carries request id 0 and ends the subscription. */
static rrc_status_t pushed_error(rrc_consumer_t *c, size_t len)
{
	rr_net_error_t e;

	if (rr_net_error_decode(c->buf.data, len, &e) != RR_OK || e.request_id != 0) {
		return RRC_ERR_PROTOCOL;
	}

	c->server_error = e.code;

	if (ends_for_good(e.code)) {
		c->ended = 1;
		return RRC_ERR_ENDED;
	}

	if (e.code == RRC_SRV_STOPPING) {
		c->stopping = 1;
	}

	return RRC_ERR_SERVER;
}

/*
 * RRC_OK with a batch of count 0 for a generation that a seek or a takeover replaced. A newer
 * generation starts a new range of delivered sequences.
 */
static rrc_status_t take_batch(rrc_consumer_t *c, size_t len)
{
	rr_net_batch_t b;
	rr_net_batch_iter_t it;

	if (rr_net_batch_decode(c->buf.data, len, &b, &it) != RR_OK ||
	    b.subscription_id != c->subscription_id) {
		return RRC_ERR_PROTOCOL;
	}

	if (generation_older(b.generation, c->generation)) {
		return RRC_OK;
	}

	if (b.generation != c->generation) {
		c->range_first = 0;
		c->range_last = 0;
	}

	c->generation = b.generation;
	return fill(c, &b, &it);
}

static rrc_status_t send_ping(rrc_consumer_t *c)
{
	uint8_t body[RR_NET_PING_BYTES];

	rr_net_ping_encode(++c->ping_token, body);
	return rrci_link_send(c->conn, RR_NET_FRAME_PING, body, sizeof(body));
}

/* 3 x keepalive_ms after the last frame, and at least keepalive_ms after the first PING since. */
static uint64_t dead_time(const rrc_consumer_t *c, uint64_t span)
{
	uint64_t at = c->conn->last_rx_us + DEAD_KEEPALIVES * span;

	return at < c->first_ping_us + span ? c->first_ping_us + span : at;
}

/*
 * Read until a batch comes or the call's time ends, with the keepalive: a PING after keepalive_ms
 * with no frame, at most one per keepalive_ms. RRC_ERR_TIMEOUT after 3 x keepalive_ms with no
 * frame and a PING unanswered for keepalive_ms: a caller that was away is pinged first.
 */
static rrc_status_t receive(rrc_consumer_t *c, uint64_t until_us)
{
	rrc_conn_t *conn = c->conn;
	uint64_t span = (uint64_t) c->keepalive_ms * 1000u;
	rrc_status_t rc = RRC_OK;

	while (rc == RRC_OK && c->batch.pub.count == 0) {
		uint64_t now = 0;

		if (rr_clock_monotonic_us(&now) != RR_OK) {
			rc = RRC_ERR_IO;
			break;
		}

		/* A PING sent before the last frame belongs to an earlier quiet time. */
		int pinged = c->ping_us > conn->last_rx_us;
		int dead = pinged && now >= dead_time(c, span);

		if (!dead && now - conn->last_rx_us >= span && (!pinged || now - c->ping_us >= span)) {
			rc = send_ping(c);
			c->first_ping_us = pinged ? c->first_ping_us : now;
			c->ping_us = now;
			pinged = 1;

			if (rc != RRC_OK) {
				break;
			}
		}

		uint64_t dead_at = dead_time(c, span);

		uint64_t ping_at = pinged ? c->ping_us + span : conn->last_rx_us + span;
		uint64_t event = pinged && dead_at < ping_at ? dead_at : ping_at;
		uint64_t end = dead || until_us < event ? until_us : event;
		uint64_t wait_us = !dead && end > now ? end - now : 0;
		uint8_t type = RRCI_NO_FRAME;
		size_t len = 0;
		uint64_t rx_before = conn->last_rx_us;

		rc = rrci_link_recv_wait(conn, (uint32_t) ((wait_us + 999u) / 1000u), &c->buf, &type, &len);

		if (rc == RRC_OK && type == RRCI_NO_FRAME) {
			/* The read can take a waiting PING or PONG and still give no frame. */
			if (dead) {
				rc = conn->last_rx_us == rx_before ? RRC_ERR_TIMEOUT : RRC_OK;
			} else if (end == until_us) {
				break;
			}

			continue;
		}

		if (rc == RRC_OK && type == RR_NET_FRAME_BATCH) {
			rc = take_batch(c, len);
		} else if (rc == RRC_OK && type == RR_NET_FRAME_ERROR) {
			rc = pushed_error(c, len);
		} else if (rc == RRC_OK) {
			rc = RRC_ERR_PROTOCOL;
		}
	}

	if (rc != RRC_OK) {
		rrci_link_close(conn);
	}

	return rc;
}

/* The i-th address of a round: the node that served last, the node of opts, then the list. */
static void round_addr(const rrc_consumer_t *c, size_t i, const char **host, uint16_t *port)
{
	if (i == 0) {
		*host = c->served.host;
		*port = c->served.port;
	} else if (i == 1) {
		*host = c->home.host;
		*port = c->home.port;
	} else {
		*host = c->nodes[i - 2u].host;
		*port = c->nodes[i - 2u].port;
	}
}

/* Whether the i-th address of a round is not dialed: the stopping node, or an earlier address. */
static int round_skips(const rrc_consumer_t *c, size_t i, int skip_served)
{
	const char *host = NULL;
	uint16_t port = 0;

	if (i == 0) {
		return skip_served;
	}

	round_addr(c, i, &host, &port);

	for (size_t j = 0; j < i; j++) {
		const char *h = NULL;
		uint16_t p = 0;

		round_addr(c, j, &h, &p);

		if (p == port && strcmp(h, host) == 0) {
			return 1;
		}
	}

	return 0;
}

/* Open the link to one address and subscribe there with RESUME, following redirects. */
static rrc_status_t attempt(rrc_consumer_t *c, const char *host, uint16_t port)
{
	rrc_conn_t *conn = c->conn;
	char *copy = rrci_str_copy(host);

	if (copy == NULL) {
		return RRC_ERR_NOMEM;
	}

	rrci_link_close(conn);
	rr_free(conn->host);
	conn->host = copy;
	conn->port = port;
	conn->reopen = false;

	rrc_status_t rc = rrci_link_open(conn);

	if (rc == RRC_ERR_SERVER) {
		c->server_error = conn->server_error;
	}

	if (rc == RRC_OK) {
		rc = subscribe(c, RR_NET_START_RESUME);

		if (rc == RRC_ERR_SERVER) {
			c->server_error = conn->server_error;

			if (ends_for_good(c->server_error)) {
				c->ended = 1;
				rc = RRC_ERR_ENDED;
			}
		}
	}

	if (rc != RRC_OK) {
		rrci_link_close(conn);
	}

	return rc;
}

/*
 * One dial round, each address once, from round_start on and around. The first try always runs;
 * no later one starts after until_us. A failed try moves round_start past it, so that calls with
 * no time for a whole round still reach every address. With nothing to dial (only the stopping
 * node) it gives that node's STOPPING.
 */
static rrc_status_t reconnect(rrc_consumer_t *c, uint64_t until_us)
{
	size_t count = c->node_count + 2u;
	size_t start = c->round_start;
	int skip_served = c->stopping;
	int tried = 0;
	rrc_status_t rc = RRC_OK;

	c->stopping = 0;

	for (size_t k = 0; k < count; k++) {
		size_t i = (start + k) % count;
		const char *host = NULL;
		uint16_t port = 0;
		uint64_t now = 0;

		if (round_skips(c, i, skip_served)) {
			continue;
		}

		if (tried > 0 && (rr_clock_monotonic_us(&now) != RR_OK || now >= until_us)) {
			break;
		}

		round_addr(c, i, &host, &port);
		tried++;
		rc = attempt(c, host, port);

		if (rc == RRC_OK) {
			c->round_start = 0;

			if (c->reconnects < INT_MAX) {
				c->reconnects++;
			}

			return RRC_OK;
		}

		c->round_start = (i + 1u) % count;

		if (rc == RRC_ERR_ENDED || rc == RRC_ERR_NOMEM) {
			return rc;
		}
	}

	if (tried == 0) {
		c->server_error = RRC_SRV_STOPPING;
		return RRC_ERR_SERVER;
	}

	return rc;
}

/* A failure inside next after which a new connection may work: a lost link or a pushed code. */
static int dropped(rrc_status_t rc)
{
	return rc == RRC_ERR_IO || rc == RRC_ERR_TIMEOUT || rc == RRC_ERR_SERVER;
}

rrc_status_t rrc_consumer_next(rrc_consumer_t *c, uint32_t timeout_ms, const rrc_batch_t **out)
{
	uint64_t start = 0;
	int dialed = 0;
	rrc_status_t rc = RRC_OK;

	if (out != NULL) {
		*out = NULL;
	}

	if (c == NULL || out == NULL) {
		return RRC_ERR_ARG;
	}

	memset(&c->batch, 0, sizeof(c->batch));

	if (c->ended) {
		return RRC_ERR_ENDED;
	}

	/* The batches that a refused seek read past are lost to this connection, not to the next. */
	if (c->skipped) {
		rrci_link_close(c->conn);
	}

	if (rr_clock_monotonic_us(&start) != RR_OK) {
		return RRC_ERR_IO;
	}

	uint64_t until = start + (uint64_t) timeout_ms * 1000u;

	if (c->conn->ssl == NULL) {
		rc = reconnect(c, until);
		dialed = 1;
	}

	if (rc == RRC_OK) {
		rc = receive(c, until);
	}

	uint64_t now = 0;

	if (dropped(rc) && !dialed && rr_clock_monotonic_us(&now) == RR_OK && now < until) {
		rc = reconnect(c, until);

		if (rc == RRC_OK) {
			rc = receive(c, until);
		}
	}

	if (rc == RRC_OK) {
		*out = &c->batch.pub;
	}

	return rc;
}

rrc_status_t rrc_consumer_ack(rrc_consumer_t *c, uint64_t sequence)
{
	uint8_t body[RR_NET_ACK_BYTES];

	if (c == NULL || sequence == 0 || sequence > c->delivered_max) {
		return RRC_ERR_ARG;
	}

	if (c->ended) {
		return RRC_ERR_ENDED;
	}

	/* The server would drop it, or take it for a message of the same number sent later. */
	if (sequence < c->range_first || sequence > c->range_last) {
		return RRC_OK;
	}

	if (c->conn->ssl == NULL) {
		return RRC_ERR_IO;
	}

	rr_net_ack_t m = {c->conn->next_id++, c->subscription_id, c->generation, sequence};

	rr_net_ack_encode(&m, body);

	rrc_status_t rc = rrci_link_send(c->conn, RR_NET_FRAME_ACK, body, sizeof(body));

	if (rc != RRC_OK) {
		rrci_link_close(c->conn);
	}

	return rc;
}

/* A batch that arrives while a seek waits for its reply is not delivered. */
static rrc_status_t skip_batch(rrc_consumer_t *c, size_t len)
{
	rr_net_batch_t b;
	rr_net_batch_iter_t it;

	if (rr_net_batch_decode(c->buf.data, len, &b, &it) != RR_OK ||
	    b.subscription_id != c->subscription_id) {
		return RRC_ERR_PROTOCOL;
	}

	/* rrc_consumer_next would have dropped an older one too. */
	if (generation_older(b.generation, c->generation)) {
		return RRC_OK;
	}

	if (!c->skipped || generation_older(c->skipped_generation, b.generation)) {
		c->skipped_generation = b.generation;
	}

	c->skipped = 1;
	return RRC_OK;
}

/* The new generation replaces every batch that was read past, unless one was already of it. */
static rrc_status_t seek_done(rrc_consumer_t *c, size_t len, uint32_t request_id, uint64_t *cursor)
{
	rr_net_seek_ok_t ok;

	if (rr_net_seek_ok_decode(c->buf.data, len, &ok) != RR_OK || ok.request_id != request_id ||
	    !generation_older(c->generation, ok.generation) ||
	    (c->skipped && !generation_older(c->skipped_generation, ok.generation))) {
		return RRC_ERR_PROTOCOL;
	}

	c->generation = ok.generation;
	c->skipped = 0;
	c->range_first = 0;
	c->range_last = 0;

	if (cursor != NULL) {
		*cursor = ok.cursor;
	}

	return RRC_OK;
}

/*
 * Send one SEEK and read to its reply. An error for this request keeps the connection. Every other
 * failure closes it.
 */
static rrc_status_t seek_once(rrc_consumer_t *c, uint8_t kind, uint64_t value, uint64_t *cursor)
{
	rrc_conn_t *conn = c->conn;
	rr_net_seek_t m = {conn->next_id++, c->subscription_id, kind, value};
	uint8_t body[RR_NET_SEEK_BYTES];
	uint64_t start = 0;
	uint64_t now = 0;
	int done = 0;

	rr_net_seek_encode(&m, body);

	rrc_status_t rc = rr_clock_monotonic_us(&start) == RR_OK ? RRC_OK : RRC_ERR_IO;

	if (rc == RRC_OK) {
		rc = rrci_link_send(conn, RR_NET_FRAME_SEEK, body, sizeof(body));
	}

	now = start;

	while (rc == RRC_OK && !done) {
		uint64_t spent_ms = (now - start) / 1000u;
		uint8_t type = RRCI_NO_FRAME;
		size_t len = 0;

		rc = rrci_link_recv_wait(
		    conn, spent_ms < conn->timeout_ms ? (uint32_t) (conn->timeout_ms - spent_ms) : 0,
		    &c->buf, &type, &len);

		if (rc == RRC_OK && type == RRCI_NO_FRAME) {
			rc = RRC_ERR_TIMEOUT;
		} else if (rc == RRC_OK && type == RR_NET_FRAME_BATCH) {
			rc = skip_batch(c, len);
		} else if (rc == RRC_OK && type == RR_NET_FRAME_SEEK_OK) {
			rc = seek_done(c, len, m.request_id, cursor);
			done = 1;
		} else if (rc == RRC_OK && type == RR_NET_FRAME_ERROR) {
			rr_net_error_t e;

			if (rr_net_error_decode(c->buf.data, len, &e) == RR_OK &&
			    e.request_id == m.request_id) {
				c->server_error = e.code;
				return RRC_ERR_SERVER;
			}

			rc = pushed_error(c, len);
		} else if (rc == RRC_OK) {
			rc = RRC_ERR_PROTOCOL;
		}

		if (rc == RRC_OK && rr_clock_monotonic_us(&now) != RR_OK) {
			rc = RRC_ERR_IO;
		}
	}

	if (rc != RRC_OK) {
		rrci_link_close(conn);
	}

	return rc;
}

rrc_status_t rrc_consumer_seek(rrc_consumer_t *c, uint8_t kind, uint64_t value, uint64_t *cursor)
{
	if (c == NULL || kind > RRC_SEEK_TIME ||
	    ((kind == RRC_SEEK_EARLIEST || kind == RRC_SEEK_LATEST) && value != 0)) {
		return RRC_ERR_ARG;
	}

	if (c->ended) {
		return RRC_ERR_ENDED;
	}

	if (c->conn->ssl == NULL) {
		return RRC_ERR_IO;
	}

	return seek_once(c, kind, value, cursor);
}

rrc_status_t rrc_consumer_ping(rrc_consumer_t *c)
{
	if (c == NULL) {
		return RRC_ERR_ARG;
	}

	if (c->ended) {
		return RRC_ERR_ENDED;
	}

	if (c->conn->ssl == NULL) {
		return RRC_ERR_IO;
	}

	rrc_status_t rc = send_ping(c);

	if (rc != RRC_OK) {
		rrci_link_close(c->conn);
	}

	return rc;
}

int rrc_consumer_reconnects(const rrc_consumer_t *c)
{
	return c->reconnects;
}

int rrc_consumer_server_error(const rrc_consumer_t *c)
{
	return c->server_error;
}

const char *rrc_consumer_peer_host(const rrc_consumer_t *c)
{
	return c->conn->host;
}

uint16_t rrc_consumer_peer_port(const rrc_consumer_t *c)
{
	return c->conn->port;
}
