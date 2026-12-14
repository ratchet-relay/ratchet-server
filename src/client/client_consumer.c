/* SPDX-License-Identifier: Apache-2.0 */

#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/frame.h"
#include "ratchet/platform/clock.h"

struct rrc_consumer {
	rrc_conn_t *conn;
	rrci_buf_t buf;
	rrc_message_t *views;
	uint32_t view_cap; /* the batch size the server granted */
	uint32_t subscription_id;
	uint32_t generation;
	uint32_t epoch;              /* counts the connections of this consumer */
	uint32_t skipped_generation; /* the newest generation of a batch that a seek read past */
	int skipped;                 /* a seek read past a batch that the server counts as sent */
	int server_error;
	int ended;
};

_Static_assert(RRC_SUB_NAME_MAX == RR_NET_SUB_NAME_BYTES, "subscription name limit");
_Static_assert(RRC_BATCH_MESSAGES_MAX == RR_NET_BATCH_COUNT_MAX, "batch count limit");
_Static_assert(RRC_SEEK_SEQUENCE == RR_NET_SEEK_SEQUENCE, "seek kind");
_Static_assert(RRC_SEEK_EARLIEST == RR_NET_SEEK_EARLIEST, "seek kind");
_Static_assert(RRC_SEEK_LATEST == RR_NET_SEEK_LATEST, "seek kind");
_Static_assert(RRC_SEEK_TIME == RR_NET_SEEK_TIME, "seek kind");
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

/* Subscribe on the connection. BUSY is tried again like NO_LEADER, with a growing wait. */
static rrc_status_t subscribe(rrc_consumer_t *c, const char *topic, const char *name,
                              const rrc_consumer_options_t *copts)
{
	rrc_conn_t *conn = c->conn;
	rr_net_subscribe_t m;
	rr_net_subscribe_ok_t ok;
	uint8_t body[RR_NET_SUBSCRIBE_FIXED + 2u * RR_NET_TOPIC_NAME_BYTES];
	uint8_t reply[RRC_REPLY_MAX];
	size_t len = 0;
	size_t rlen = 0;
	rrc_status_t rc = RRC_ERR_SERVER;

	memset(&m, 0, sizeof(m));
	m.form = RR_NET_SUB_BATCH;
	m.start = copts != NULL ? (uint8_t) copts->start : RR_NET_START_RESUME;
	m.batch_max_messages = copts != NULL ? copts->batch_max_messages : 0;
	m.batch_max_bytes = copts != NULL ? copts->batch_max_bytes : 0;
	snprintf(m.name, sizeof(m.name), "%s", name);
	snprintf(m.topic, sizeof(m.topic), "%s", topic);

	for (uint32_t attempt = 0; attempt <= conn->max_redirects; attempt++) {
		m.request_id = conn->next_id++;

		if (rr_net_subscribe_encode(&m, body, &len) != RR_OK) {
			return RRC_ERR_ARG;
		}

		rc = rrci_request(conn, RR_NET_FRAME_SUBSCRIBE, body, len, RR_NET_FRAME_SUBSCRIBE_OK, reply,
		                  sizeof(reply), &rlen);

		if (rc != RRC_ERR_SERVER || conn->server_error != RRC_SRV_BUSY) {
			break;
		}

		rr_clock_sleep_ms(RRC_RETRY_WAIT_MS * (attempt + 1));
	}

	if (rc != RRC_OK) {
		return rc;
	}

	if (rr_net_subscribe_ok_decode(reply, rlen, &ok) != RR_OK || ok.batch_max_messages == 0 ||
	    ok.batch_max_messages > RR_NET_BATCH_COUNT_MAX) {
		return RRC_ERR_PROTOCOL;
	}

	c->subscription_id = ok.subscription_id;
	c->generation = ok.generation;
	c->view_cap = ok.batch_max_messages;
	c->epoch++;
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
	rr_free(c);
}

rrc_status_t rrc_consumer_open(const rrc_options_t *opts, const char *topic, const char *name,
                               const rrc_consumer_options_t *copts, rrc_consumer_t **out,
                               int *server_error)
{
	if (server_error != NULL) {
		*server_error = RRC_SRV_NONE;
	}

	if (out == NULL || !name_valid(topic, RR_NET_TOPIC_NAME_BYTES) ||
	    !name_valid(name, RRC_SUB_NAME_MAX) ||
	    (copts != NULL &&
	     (copts->batch_max_messages > RRC_BATCH_MESSAGES_MAX || copts->start > RRC_START_LATEST))) {
		return RRC_ERR_ARG;
	}

	rrc_consumer_t *c = RR_NEW(RR_MEM_CLIENT, rrc_consumer_t);

	if (c == NULL) {
		return RRC_ERR_NOMEM;
	}

	rrc_status_t rc = rrc_connect(opts, &c->conn);

	if (rc == RRC_OK) {
		rc = subscribe(c, topic, name, copts);
	}

	if (rc == RRC_ERR_SERVER && server_error != NULL) {
		*server_error = c->conn->server_error;
	}

	if (rc == RRC_OK) {
		c->views = rr_alloc(RR_MEM_CLIENT, (size_t) c->view_cap * sizeof(rrc_message_t));
		rc = c->views != NULL ? RRC_OK : RRC_ERR_NOMEM;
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

/* Turn the BATCH in the buffer into message views. */
static rrc_status_t fill(rrc_consumer_t *c, const rr_net_batch_t *b, rr_net_batch_iter_t *it,
                         rrc_batch_t *out)
{
	if (b->count > c->view_cap) {
		return RRC_ERR_PROTOCOL;
	}

	uint64_t last = 0;

	for (uint32_t i = 0; i < b->count; i++) {
		rr_net_batch_entry_t e;
		rrc_message_t *m = &c->views[i];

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
		m->redelivered = (e.flags & RR_NET_DELIVER_REDELIVERED) != 0 ? 1 : 0;
		m->txn_first = (e.flags & RR_NET_DELIVER_TXN_FIRST) != 0 ? 1 : 0;
		m->txn_last = (e.flags & RR_NET_DELIVER_TXN_LAST) != 0 ? 1 : 0;
	}

	if (rr_net_batch_finish(it) != RR_OK) {
		return RRC_ERR_PROTOCOL;
	}

	out->messages = c->views;
	out->count = b->count;
	out->first_sequence = b->first_sequence;
	out->last_sequence = last;
	out->generation_ = b->generation;
	out->epoch_ = c->epoch;
	return RRC_OK;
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

	return RRC_ERR_SERVER;
}

/* RRC_OK with out->count 0 for a batch of a generation that a seek or a takeover replaced. */
static rrc_status_t take_batch(rrc_consumer_t *c, size_t len, rrc_batch_t *out)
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

	c->generation = b.generation;
	return fill(c, &b, &it, out);
}

rrc_status_t rrc_consumer_next(rrc_consumer_t *c, uint32_t timeout_ms, rrc_batch_t *out)
{
	uint64_t start = 0;
	uint64_t now = 0;
	rrc_status_t rc = RRC_OK;

	if (c == NULL || out == NULL) {
		return RRC_ERR_ARG;
	}

	memset(out, 0, sizeof(*out));

	if (c->ended) {
		return RRC_ERR_ENDED;
	}

	/* The batches that a refused seek read past are lost to this connection. */
	if (c->skipped) {
		rrci_link_close(c->conn);
	}

	if (c->conn->ssl == NULL || rr_clock_monotonic_us(&start) != RR_OK) {
		return RRC_ERR_IO;
	}

	now = start;

	while (rc == RRC_OK && out->count == 0) {
		uint64_t spent_ms = (now - start) / 1000u;
		uint8_t type = RRCI_NO_FRAME;
		size_t len = 0;

		rc = rrci_link_recv_wait(c->conn,
		                         spent_ms < timeout_ms ? (uint32_t) (timeout_ms - spent_ms) : 0,
		                         &c->buf, &type, &len);

		if (rc == RRC_OK && type == RRCI_NO_FRAME) {
			return RRC_OK;
		}

		if (rc == RRC_OK && type == RR_NET_FRAME_BATCH) {
			rc = take_batch(c, len, out);
		} else if (rc == RRC_OK && type == RR_NET_FRAME_ERROR) {
			rc = pushed_error(c, len);
		} else if (rc == RRC_OK) {
			rc = RRC_ERR_PROTOCOL;
		}

		if (rc == RRC_OK && rr_clock_monotonic_us(&now) != RR_OK) {
			rc = RRC_ERR_IO;
		}
	}

	if (rc != RRC_OK) {
		rrci_link_close(c->conn);
	}

	return rc;
}

rrc_status_t rrc_consumer_ack_to(rrc_consumer_t *c, const rrc_batch_t *batch, uint64_t sequence)
{
	uint8_t body[RR_NET_ACK_BYTES];

	if (c == NULL || batch == NULL || batch->count == 0 || sequence < batch->first_sequence ||
	    sequence > batch->last_sequence) {
		return RRC_ERR_ARG;
	}

	if (c->ended) {
		return RRC_ERR_ENDED;
	}

	/* The server would drop it, or take it for a message of the same number sent later. */
	if (batch->epoch_ != c->epoch || batch->generation_ != c->generation) {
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

rrc_status_t rrc_consumer_ack(rrc_consumer_t *c, const rrc_batch_t *batch)
{
	return rrc_consumer_ack_to(c, batch, batch != NULL ? batch->last_sequence : 0);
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

	if (cursor != NULL) {
		*cursor = ok.cursor;
	}

	return RRC_OK;
}

/*
 * Send one SEEK and read to its reply. *refused is set when the server answered with an error for
 * this request: the connection stays. Every other failure closes it.
 */
static rrc_status_t seek_once(rrc_consumer_t *c, uint8_t kind, uint64_t value, uint64_t *cursor,
                              int *refused)
{
	rrc_conn_t *conn = c->conn;
	rr_net_seek_t m = {conn->next_id++, c->subscription_id, kind, value};
	uint8_t body[RR_NET_SEEK_BYTES];
	uint64_t start = 0;
	uint64_t now = 0;
	int done = 0;

	*refused = 0;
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
				*refused = 1;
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
	rrc_status_t rc = RRC_ERR_SERVER;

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

	for (uint32_t attempt = 0; attempt <= c->conn->max_redirects; attempt++) {
		int refused = 0;

		if (attempt > 0) {
			rr_clock_sleep_ms(RRC_RETRY_WAIT_MS * attempt);
		}

		rc = seek_once(c, kind, value, cursor, &refused);

		if (!refused || c->server_error != RRC_SRV_NO_LEADER) {
			break;
		}
	}

	return rc;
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
