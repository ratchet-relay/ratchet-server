/* SPDX-License-Identifier: AGPL-3.0-only */

#include <inttypes.h>
#include <stdatomic.h>
#include <string.h>

#include "ratchet/client/rr_client_frames.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/platform/thread.h"
#include "rr_bench.h"

_Static_assert(BENCH_PUB_BATCH_MAX == RR_NET_PUBLISH_COUNT_MAX, "a request is one PUBLISH frame");
_Static_assert(BENCH_CONNECTIONS_MAX <= UINT16_MAX + 1u, "the connection takes 2 bytes of an id");
_Static_assert(sizeof(((rr_record_t *) 0)->idem_key) == RRC_ID_BYTES, "one message id");

/* A thread that waits wakes this often to see whether the run was stopped. */
#define STEP_MS 100u
#define TIMEOUT_DEFAULT_MS 10000u
#define REPLY_MAX 64u

/* One frame that awaits its reply. A request has one, or three with --txn. */
typedef struct slot {
	uint64_t planned_us;
	uint32_t request_id;
	uint32_t messages; /* of the request, on the frame that ends it */
	uint8_t reply;     /* the frame type that answers it */
	bool last;         /* its reply ends the request */
	bool drain;        /* the closing publish of a run with --ack=none */
} slot_t;

typedef struct worker {
	bench_publish_run_t *run;
	rr_thread_t thread;
	uint32_t index;
	rrc_conn_t *conn;
	uint8_t *frame; /* the body of one PUBLISH */
	size_t frame_cap;
	uint8_t *value; /* the value of a message: the header, then seeded bytes */
	rrcf_buf_t in;
	slot_t *slots; /* a ring */
	uint32_t slot_cap;
	uint32_t head;
	uint32_t used;
	uint32_t open; /* requests in the ring */
	uint64_t next; /* the number of this connection's next request, from 0 */
	uint64_t seq;  /* of the next message */
	uint64_t progress_us;
	bool head_failed;
	bool waited; /* the request that is due already counted a full window */
	bool drained;
	uint32_t head_conflicts;
	rrc_status_t first_error;
	int first_server_error;
	uint64_t messages;
	uint64_t transactions;
	bench_pub_report_t pub;
	bench_hist_t hist;
	bool lock_ready;
	rr_mutex_t lock; /* guards iv_hist and iv_errors, which the poller takes at an interval end */
	bench_hist_t iv_hist;
	uint64_t iv_errors;
} worker_t;

struct bench_publish_run {
	bench_publish_t c;
	rrc_options_t *opts; /* built from c.conn, read by every thread */
	bench_sample_t before;
	size_t topic_len;
	uint64_t requests_max; /* in all, over every connection; UINT64_MAX with a duration */
	uint64_t t0_us;
	uint64_t wall0_us;
	uint64_t end_us; /* of a run with a duration, else UINT64_MAX */
	uint32_t timeout_ms;
	_Atomic uint32_t ready;   /* threads that connected and found the leader */
	_Atomic uint32_t refused; /* threads that could not */
	_Atomic uint32_t running; /* threads that did not end */
	_Atomic bool go;
	_Atomic bool stop;
	_Atomic bool failed; /* a clock or a lock failed */
	bool begun;          /* go was set: before is taken */
	uint32_t started;
	bench_interval_t iv;
	worker_t workers[];
};

void bench_publish_defaults(bench_publish_t *c)
{
	memset(c, 0, sizeof(*c));
	c->conn.host = "127.0.0.1";
	c->conn.port = 7443u;
	c->connections = 1u;
	c->inflight = 16u;
	c->count = 10000u;
	c->message_bytes = 1024u;
	c->batch = 1u;
	c->seed = 1u;
}

/* The bytes of one encoded message in a PUBLISH body. */
static rr_status_t message_bytes(const bench_publish_t *c, size_t *out)
{
	static const uint8_t any = 0;
	rr_record_t rec = {0};
	size_t rec_len = 0;

	/* The size reads no value byte, but a value of a length must have a pointer. */
	rec.value = &any;
	rec.value_len = c->message_bytes;

	rr_status_t st = rr_record_size(&rec, &rec_len);

	*out = 1u + strlen(c->topic) + rec_len;
	return st;
}

/* One PUBLISH body and one value, per connection. */
static uint64_t send_memory(const bench_publish_t *c, size_t msg_len)
{
	return (uint64_t) c->connections *
	       (RR_NET_PUBLISH_FIXED + (uint64_t) c->batch * msg_len + c->message_bytes);
}

rr_status_t bench_publish_check(const bench_publish_t *c)
{
	const char *why = NULL;

	if (c->connections == 0 || c->connections > BENCH_CONNECTIONS_MAX) {
		fprintf(stderr, "rr_bench: --connections is 1 to %u (--connections = %u)\n",
		        BENCH_CONNECTIONS_MAX, (unsigned) c->connections);
		return RR_ERR_INVALID;
	}

	if (c->rate > BENCH_PUB_RATE_MAX) {
		fprintf(stderr, "rr_bench: --rate is at most %u (--rate = %" PRIu64 ")\n",
		        BENCH_PUB_RATE_MAX, c->rate);
		return RR_ERR_INVALID;
	}

	if (c->inflight == 0 || c->inflight > BENCH_PUB_INFLIGHT_MAX) {
		fprintf(stderr, "rr_bench: --inflight is 1 to %u (--inflight = %u)\n",
		        BENCH_PUB_INFLIGHT_MAX, (unsigned) c->inflight);
		return RR_ERR_INVALID;
	}

	if (c->batch == 0 || c->batch > BENCH_PUB_BATCH_MAX) {
		fprintf(stderr, "rr_bench: --batch is 1 to %u, the most of one PUBLISH (--batch = %u)\n",
		        BENCH_PUB_BATCH_MAX, (unsigned) c->batch);
		return RR_ERR_INVALID;
	}

	if (c->message_bytes < BENCH_PUB_HEADER_BYTES || c->message_bytes > (8u << 20)) {
		fprintf(stderr,
		        "rr_bench: --message-size is %u bytes to 8MB, room for the header of the "
		        "run (--message-size = %u)\n",
		        BENCH_PUB_HEADER_BYTES, (unsigned) c->message_bytes);
		return RR_ERR_INVALID;
	}

	if (c->topic == NULL) {
		why = "--topic is required";
	} else if (!rr_topic_name_valid(c->topic)) {
		why = "--topic is not a valid topic name";
	} else if (c->conn.cert_file == NULL || c->conn.key_file == NULL || c->conn.ca_file == NULL) {
		why = "--cert, --key and --ca are required";
	} else if (c->count > 0 && c->duration_us > 0) {
		why = "--count and --duration do not go together";
	} else if (c->count == 0 && c->duration_us == 0) {
		why = "--count or --duration is required";
	} else if (c->library && c->txn) {
		why = "--client=library does not go with --txn=on: the library publishes outside a "
		      "transaction";
	} else if (c->library && c->ack_none) {
		why = "--client=library does not go with --ack=none: the library asks for a reply to each "
		      "publish";
	} else if (c->batch > 1u && !c->txn) {
		why = "--batch above 1 needs --txn=on: a publish alone carries one message";
	} else if (c->ack_none && c->txn) {
		why = "--ack=none does not go with --txn=on: a transaction always replies";
	}

	if (why != NULL) {
		fprintf(stderr, "rr_bench: %s\n", why);
		return RR_ERR_INVALID;
	}

	size_t msg_len = 0;

	if (message_bytes(c, &msg_len) != RR_OK) {
		fprintf(stderr, "rr_bench: a message of %u bytes cannot be encoded\n",
		        (unsigned) c->message_bytes);
		return RR_ERR_INVALID;
	}

	uint64_t mem = send_memory(c, msg_len);

	if (mem > BENCH_PUB_SEND_MEM_MAX) {
		fprintf(stderr,
		        "rr_bench: the send buffers need %" PRIu64 " bytes, at most %" PRIu64
		        " (--connections x (--batch x --message-size + --message-size))\n",
		        mem, (uint64_t) BENCH_PUB_SEND_MEM_MAX);
		return RR_ERR_INVALID;
	}

	return RR_OK;
}

static bool now_us(bench_publish_run_t *run, uint64_t *out)
{
	if (rr_clock_monotonic_us(out) != RR_OK) {
		atomic_store(&run->failed, true);
		return false;
	}

	return true;
}

/* Request j of the run: j x batch / rate seconds after the start, without an overflow. */
static uint64_t planned_us(const bench_publish_run_t *run, uint64_t j)
{
	uint64_t m = j * run->c.batch;
	uint64_t rate = run->c.rate;

	return run->t0_us + m / rate * 1000000u + m % rate * 1000000u / rate;
}

static void fail(worker_t *w, rrc_status_t st)
{
	if (w->first_error == RRC_OK) {
		w->first_error = st;
		w->first_server_error = st == RRC_ERR_SERVER ? rrc_last_server_error(w->conn) : 0;
	}
}

static void server_fail(worker_t *w, int code)
{
	if (w->first_error == RRC_OK) {
		w->first_error = RRC_ERR_SERVER;
		w->first_server_error = code;
	}
}

static void interval_error(worker_t *w, uint64_t n)
{
	if (w->run->iv.out == NULL) {
		return;
	}

	if (rr_mutex_lock(&w->lock) != RR_OK) {
		atomic_store(&w->run->failed, true);
		return;
	}

	w->iv_errors += n;

	if (rr_mutex_unlock(&w->lock) != RR_OK) {
		atomic_store(&w->run->failed, true);
	}
}

static void latency(worker_t *w, uint64_t us)
{
	bench_hist_record(&w->hist, us);

	if (w->run->iv.out == NULL) {
		return;
	}

	if (rr_mutex_lock(&w->lock) != RR_OK) {
		atomic_store(&w->run->failed, true);
		return;
	}

	bench_hist_record(&w->iv_hist, us);

	if (rr_mutex_unlock(&w->lock) != RR_OK) {
		atomic_store(&w->run->failed, true);
	}
}

/* Every request that awaits a reply failed: the connection cannot be used again. */
static void broken(worker_t *w, rrc_status_t st)
{
	fail(w, st);
	w->pub.errors += w->open;
	interval_error(w, w->open);
	w->open = 0;
	w->used = 0;
}

/* Message seq of this connection: its id into id, its header into the value. */
static void next_message(worker_t *w, uint64_t planned, uint8_t *id)
{
	const bench_publish_run_t *run = w->run;

	rr_put_le64(id, run->c.run_id);
	rr_put_le16(id + 8, (uint16_t) w->index);
	rr_put_le16(id + 10, (uint16_t) w->seq);
	rr_put_le32(id + 12, (uint32_t) (w->seq >> 16));

	memcpy(w->value, BENCH_PUB_MARKER, 4);
	rr_put_le64(w->value + 4, run->c.run_id);
	rr_put_le32(w->value + 12, w->index);
	rr_put_le64(w->value + 16, w->seq);
	rr_put_le64(w->value + 24, run->wall0_us + (planned - run->t0_us));
	w->seq++;
}

/* Write the next message of this connection into the PUBLISH body at out. */
static rr_status_t put_message(worker_t *w, uint64_t planned, uint8_t *out, size_t cap, size_t *len)
{
	rr_record_t rec = {0};

	next_message(w, planned, rec.idem_key);
	rec.value = w->value;
	rec.value_len = w->run->c.message_bytes;
	return rr_net_publish_msg_encode(w->run->c.topic, &rec, out, cap, len);
}

static void push(worker_t *w, uint32_t id, uint8_t reply, uint64_t planned, uint32_t messages,
                 bool last)
{
	slot_t *s = &w->slots[(w->head + w->used) % w->slot_cap];

	s->planned_us = planned;
	s->request_id = id;
	s->messages = messages;
	s->reply = reply;
	s->last = last;
	s->drain = false;
	w->used++;
}

/* The PUBLISH of count messages. Its request id is returned in *id. */
static rrc_status_t send_publish(worker_t *w, uint8_t mode, uint8_t ack, uint32_t count,
                                 uint64_t planned, uint32_t *id)
{
	rr_net_publish_t head = {0};
	size_t pos = RR_NET_PUBLISH_FIXED;

	head.request_id = rrcf_next_id(w->conn);
	head.mode = mode;
	head.ack = ack;
	head.count = (uint16_t) count;
	rr_net_publish_head_encode(&head, w->frame);

	for (uint32_t i = 0; i < count; i++) {
		size_t len = 0;

		if (put_message(w, planned, w->frame + pos, w->frame_cap - pos, &len) != RR_OK) {
			return RRC_ERR_ARG;
		}

		pos += len;
	}

	*id = head.request_id;
	return rrcf_send(w->conn, RR_NET_FRAME_PUBLISH, w->frame, pos);
}

static rrc_status_t send_txn(worker_t *w, uint64_t planned)
{
	const bench_publish_t *c = &w->run->c;
	rr_net_begin_t begin = {.request_id = rrcf_next_id(w->conn)};
	rr_net_txn_ref_t commit = {0};
	uint8_t begin_body[RR_NET_BEGIN_MAX];
	uint8_t commit_body[RR_NET_COMMIT_BYTES];
	size_t begin_len = 0;
	uint32_t pub_id = 0;

	memcpy(begin.topic, c->topic, w->run->topic_len + 1u);

	if (rr_net_begin_encode(&begin, begin_body, &begin_len) != RR_OK) {
		return RRC_ERR_ARG;
	}

	rrc_status_t rc = rrcf_send(w->conn, RR_NET_FRAME_BEGIN, begin_body, begin_len);

	if (rc != RRC_OK) {
		return rc;
	}

	push(w, begin.request_id, RR_NET_FRAME_BEGIN_OK, planned, 0, false);
	rc = send_publish(w, RR_NET_PUBLISH_IN_TXN, RR_NET_ACK_COMMIT, c->batch, planned, &pub_id);

	if (rc != RRC_OK) {
		return rc;
	}

	push(w, pub_id, RR_NET_FRAME_PUBLISH_OK, planned, c->batch, false);
	commit.request_id = rrcf_next_id(w->conn);
	rr_net_txn_ref_encode(&commit, commit_body);
	rc = rrcf_send(w->conn, RR_NET_FRAME_COMMIT, commit_body, sizeof(commit_body));

	if (rc == RRC_OK) {
		push(w, commit.request_id, RR_NET_FRAME_COMMIT_OK, planned, c->batch, true);
	}

	return rc;
}

/* One message through rrc_publish_send; its tag is the low 32 bits of its sequence. */
static rrc_status_t send_library(worker_t *w, uint64_t planned)
{
	const bench_publish_t *c = &w->run->c;
	uint8_t id[RRC_ID_BYTES];
	uint32_t tag = (uint32_t) w->seq;

	next_message(w, planned, id);

	rrc_status_t rc =
	    rrc_publish_send(w->conn, c->topic, id, NULL, 0, w->value, c->message_bytes, NULL, 0, tag);

	if (rc == RRC_OK) {
		push(w, tag, RR_NET_FRAME_PUBLISH_OK, planned, 1u, true);
	}

	return rc;
}

/* Send the next request. With --ack=none it is done once it is written. */
static rrc_status_t send_request(worker_t *w, uint64_t planned, uint64_t now)
{
	const bench_publish_t *c = &w->run->c;
	uint32_t id = 0;
	rrc_status_t rc;

	w->next++;
	w->pub.requests++;
	w->waited = false;

	if (w->used == 0) {
		w->progress_us = now;
	}

	if (c->txn) {
		rc = send_txn(w, planned);
	} else if (c->library) {
		rc = send_library(w, planned);
	} else {
		rc = send_publish(w, RR_NET_PUBLISH_ALONE,
		                  c->ack_none ? RR_NET_ACK_NONE : RR_NET_ACK_COMMIT, 1u, planned, &id);

		if (rc == RRC_OK && !c->ack_none) {
			push(w, id, RR_NET_FRAME_PUBLISH_OK, planned, 1u, true);
		}
	}

	if (rc != RRC_OK) {
		/* The request that failed to go out counts once, with the ones that await a reply. */
		w->open++;
		broken(w, rc);
		return rc;
	}

	if (c->ack_none) {
		uint64_t sent = 0;

		if (!now_us(w->run, &sent)) {
			return RRC_ERR_IO;
		}

		w->messages++;
		w->transactions++;
		latency(w, sent > planned ? sent - planned : 0);
		return RRC_OK;
	}

	w->open++;
	return RRC_OK;
}

/* The closing publish of a run with --ack=none: its reply shows the node took the ones before. */
static rrc_status_t send_drain(worker_t *w, uint64_t now)
{
	uint32_t id = 0;
	rrc_status_t rc = send_publish(w, RR_NET_PUBLISH_ALONE, RR_NET_ACK_COMMIT, 1u, now, &id);

	w->drained = true;
	w->pub.requests++;
	w->progress_us = now;

	if (rc != RRC_OK) {
		w->open++;
		broken(w, rc);
		return rc;
	}

	push(w, id, RR_NET_FRAME_PUBLISH_OK, now, 1u, true);
	w->slots[(w->head + w->used - 1u) % w->slot_cap].drain = true;
	w->open++;
	return RRC_OK;
}

static void end_request(worker_t *w, const slot_t *s, uint64_t now)
{
	uint64_t us = now > s->planned_us ? now - s->planned_us : 0;

	w->open--;
	w->pub.conflicts += w->head_conflicts;

	if (w->head_failed) {
		w->pub.errors++;
		interval_error(w, 1u);
	} else if (s->drain) {
		w->messages += s->messages - w->head_conflicts;
		w->transactions++;
		w->pub.drain_us = us > w->pub.drain_us ? us : w->pub.drain_us;
	} else {
		w->messages += s->messages - w->head_conflicts;
		w->transactions++;
		latency(w, us);
	}

	w->head_failed = false;
	w->head_conflicts = 0;
}

/* The statuses of a PUBLISH_OK: a conflict is counted, anything else is a protocol error. */
static rrc_status_t publish_ok(worker_t *w, const slot_t *s, size_t len)
{
	uint8_t statuses[RR_NET_PUBLISH_COUNT_MAX];
	uint32_t id = 0;
	uint16_t n = 0;

	if (rr_net_publish_ok_decode(w->in.data, len, &id, statuses, &n) != RR_OK ||
	    id != s->request_id) {
		return RRC_ERR_PROTOCOL;
	}

	uint32_t want = s->last ? s->messages : w->run->c.batch;

	if (n != want) {
		return RRC_ERR_PROTOCOL;
	}

	for (uint16_t i = 0; i < n; i++) {
		if (statuses[i] == RR_NET_MSG_CONFLICT) {
			w->head_conflicts++;
		} else if (statuses[i] != RR_NET_MSG_OK) {
			return RRC_ERR_PROTOCOL;
		}
	}

	return RRC_OK;
}

/* One frame from the node. The node answers the frames of a connection in order. */
static rrc_status_t take_reply(worker_t *w, uint8_t type, size_t len, uint64_t now)
{
	if (type == RR_NET_FRAME_REDIRECT) {
		w->pub.redirects++;
		return RRC_ERR_REDIRECTS;
	}

	if (w->used == 0) {
		return RRC_ERR_PROTOCOL;
	}

	slot_t s = w->slots[w->head];
	rrc_status_t rc = RRC_OK;

	if (type == RR_NET_FRAME_ERROR) {
		rr_net_error_t e;

		if (rr_net_error_decode(w->in.data, len, &e) != RR_OK || e.request_id != s.request_id) {
			return RRC_ERR_PROTOCOL;
		}

		server_fail(w, e.code);
		w->head_failed = true;
	} else if (type == RR_NET_FRAME_EXT_REJECTED) {
		rr_net_ext_rejected_t j;

		if (rr_net_ext_rejected_decode(w->in.data, len, &j) != RR_OK ||
		    j.request_id != s.request_id) {
			return RRC_ERR_PROTOCOL;
		}

		fail(w, RRC_ERR_REJECTED);
		w->head_failed = true;
	} else if (type != s.reply || len < 4u || rr_get_le32(w->in.data) != s.request_id) {
		return RRC_ERR_PROTOCOL;
	} else if (type == RR_NET_FRAME_PUBLISH_OK) {
		rc = publish_ok(w, &s, len);
	} else if (type == RR_NET_FRAME_BEGIN_OK) {
		rr_net_begin_ok_t ok;

		rc = rr_net_begin_ok_decode(w->in.data, len, &ok) == RR_OK ? RRC_OK : RRC_ERR_PROTOCOL;
	} else {
		rr_net_commit_ok_t ok;

		rc = rr_net_commit_ok_decode(w->in.data, len, &ok) == RR_OK ? RRC_OK : RRC_ERR_PROTOCOL;
	}

	if (rc != RRC_OK) {
		return rc;
	}

	w->head = (w->head + 1u) % w->slot_cap;
	w->used--;
	w->progress_us = now;

	if (s.last) {
		end_request(w, &s, now);
	}

	return RRC_OK;
}

/* Wait up to wait_ms for a frame and take it. */
static rrc_status_t read_reply(worker_t *w, uint32_t wait_ms)
{
	uint8_t type = 0;
	size_t len = 0;
	uint64_t now = 0;
	rrc_status_t rc = rrcf_recv_wait(w->conn, wait_ms, &w->in, &type, &len);

	if (rc != RRC_OK || type == 0) {
		return rc;
	}

	if (!now_us(w->run, &now)) {
		return RRC_ERR_IO;
	}

	return take_reply(w, type, len, now);
}

/* One answer of rrc_publish_poll, for the oldest message that awaits one. */
static rrc_status_t take_answer(worker_t *w, const rrc_publish_done_t *d, uint64_t now)
{
	if (w->used == 0 || (uint32_t) d->tag != w->slots[w->head].request_id) {
		return RRC_ERR_PROTOCOL;
	}

	if (d->status == RRC_ERR_REDIRECT) {
		w->pub.redirects++;
		return RRC_ERR_REDIRECTS;
	}

	if (d->status == RRC_ERR_SERVER) {
		server_fail(w, d->server_error);
		w->head_failed = true;
	} else if (d->status == RRC_ERR_REJECTED) {
		fail(w, RRC_ERR_REJECTED);
		w->head_failed = true;
	} else if (d->status != RRC_OK) {
		return (rrc_status_t) d->status;
	} else if (d->result == RRC_PUBLISH_CONFLICT) {
		w->head_conflicts++;
	}

	slot_t s = w->slots[w->head];

	w->head = (w->head + 1u) % w->slot_cap;
	w->used--;
	w->progress_us = now;
	end_request(w, &s, now);
	return RRC_OK;
}

/* Wait up to wait_ms for the first answer, then take every answer that came. */
static rrc_status_t read_answers(worker_t *w, uint32_t wait_ms)
{
	const rrc_publish_done_t *d = NULL;
	uint64_t now = 0;
	rrc_status_t rc = rrc_publish_poll(w->conn, wait_ms, &d);

	if (rc != RRC_OK || d == NULL) {
		return rc;
	}

	if (!now_us(w->run, &now)) {
		return RRC_ERR_IO;
	}

	while (rc == RRC_OK && d != NULL) {
		rc = take_answer(w, d, now);

		if (rc == RRC_OK) {
			rc = rrc_publish_poll(w->conn, 0, &d);
		}
	}

	return rc;
}

/* Whether the request of number next is in the run, and when it is due. */
static bool due(worker_t *w, uint64_t now, uint64_t *planned)
{
	const bench_publish_run_t *run = w->run;
	uint64_t j = w->next * run->c.connections + w->index;

	if (j >= run->requests_max || w->seq + run->c.batch > BENCH_PUB_SEQ_MAX) {
		return false;
	}

	*planned = run->c.rate > 0 ? planned_us(run, j) : now;
	return *planned < run->end_us;
}

static uint32_t wait_ms_until(uint64_t now, uint64_t planned)
{
	uint64_t ms = planned > now ? (planned - now) / 1000u : 0;

	return ms < STEP_MS ? (uint32_t) ms : STEP_MS;
}

static void work_loop(worker_t *w)
{
	bench_publish_run_t *run = w->run;
	const bench_publish_t *c = &run->c;
	uint64_t now = 0;

	while (!atomic_load(&run->stop) && now_us(run, &now)) {
		uint64_t planned = 0;
		bool more = due(w, now, &planned);
		rrc_status_t rc = RRC_OK;

		if (w->used > 0 && now - w->progress_us >= (uint64_t) run->timeout_ms * 1000u) {
			broken(w, RRC_ERR_TIMEOUT);
			return;
		}

		if (more && planned <= now && w->open < c->inflight) {
			rc = send_request(w, planned, now);

			/* No reply comes for a publish without one: look for a REDIRECT. */
			if (rc == RRC_OK && c->ack_none) {
				rc = read_reply(w, 0);
			}
		} else if (!more && w->used == 0) {
			if (!c->ack_none || w->drained) {
				return;
			}

			rc = send_drain(w, now);
		} else {
			if (more && planned <= now && !w->waited) {
				w->pub.window_full++;
				w->waited = true;
			}

			uint32_t wait = more && w->open < c->inflight ? wait_ms_until(now, planned) : STEP_MS;

			rc = c->library ? read_answers(w, wait) : read_reply(w, wait);
		}

		if (rc != RRC_OK) {
			broken(w, rc);
			return;
		}
	}

	if (atomic_load(&run->stop)) {
		broken(w, RRC_ERR_IO);
	}
}

/* Connect, check the frame limit, and find the leader of the topic: BEGIN then ROLLBACK. */
static rrc_status_t setup(worker_t *w)
{
	const bench_publish_run_t *run = w->run;
	rrc_status_t rc = rrc_connect(run->opts, &w->conn);

	if (rc != RRC_OK) {
		return rc;
	}

	const rrc_server_info_t *info = rrc_server_info(w->conn);

	if (w->frame_cap > info->max_frame_bytes || run->c.message_bytes > info->max_message_bytes) {
		fprintf(stderr,
		        "rr_bench: a request of %zu bytes or a message of %u bytes is above the node's "
		        "limits (max_frame_bytes = %u, max_message_bytes = %u)\n",
		        w->frame_cap, (unsigned) run->c.message_bytes, (unsigned) info->max_frame_bytes,
		        (unsigned) info->max_message_bytes);
		return RRC_ERR_ARG;
	}

	if (run->c.library && run->c.inflight > info->max_in_flight) {
		if (w->index == 0) {
			fprintf(stderr,
			        "rr_bench: --inflight = %u is above the node's client_max_in_flight = %u: "
			        "--client=library sends no more than that\n",
			        (unsigned) run->c.inflight, (unsigned) info->max_in_flight);
		}

		return RRC_ERR_ARG;
	}

	if (w->index == 0) {
		fprintf(stderr, "rr_bench: the node reads up to %u requests of a connection at once\n",
		        (unsigned) info->max_in_flight);

		if (run->c.inflight > info->max_in_flight) {
			fprintf(stderr,
			        "rr_bench: --inflight = %u is above that (client_max_in_flight = %u): the "
			        "rest of the window waits in the socket\n",
			        (unsigned) run->c.inflight, (unsigned) info->max_in_flight);
		}
	}

	rr_net_begin_t begin = {.request_id = rrcf_next_id(w->conn)};
	rr_net_txn_ref_t rollback = {0};
	uint8_t body[RR_NET_BEGIN_MAX];
	uint8_t reply[REPLY_MAX];
	size_t len = 0;

	memcpy(begin.topic, run->c.topic, run->topic_len + 1u);

	if (rr_net_begin_encode(&begin, body, &len) != RR_OK) {
		return RRC_ERR_ARG;
	}

	rc = rrcf_request(w->conn, RR_NET_FRAME_BEGIN, body, len, RR_NET_FRAME_BEGIN_OK, reply,
	                  sizeof(reply), &len);

	if (rc != RRC_OK) {
		return rc;
	}

	rollback.request_id = rrcf_next_id(w->conn);
	rr_net_txn_ref_encode(&rollback, body);
	return rrcf_request(w->conn, RR_NET_FRAME_ROLLBACK, body, RR_NET_ROLLBACK_BYTES,
	                    RR_NET_FRAME_ROLLBACK_OK, reply, sizeof(reply), &len);
}

static void *work(void *arg)
{
	worker_t *w = arg;
	bench_publish_run_t *run = w->run;
	rrc_status_t rc = setup(w);

	if (rc != RRC_OK) {
		fail(w, rc);
		atomic_fetch_add(&run->refused, 1u);
	} else {
		atomic_fetch_add(&run->ready, 1u);

		while (!atomic_load(&run->go)) {
			rr_clock_sleep_us(100u);
		}

		if (!atomic_load(&run->stop)) {
			work_loop(w);
		}
	}

	rrc_close(w->conn);
	w->conn = NULL;
	atomic_fetch_sub(&run->running, 1u);
	return NULL;
}

static rr_status_t worker_init(bench_publish_run_t *run, worker_t *w, uint32_t index,
                               size_t msg_len)
{
	const bench_publish_t *c = &run->c;

	w->run = run;
	w->index = index;
	w->frame_cap = RR_NET_PUBLISH_FIXED + (size_t) c->batch * msg_len;
	w->slot_cap = c->inflight * (c->txn ? 3u : 1u) + 1u;
	w->frame = rr_alloc(RR_MEM_MISC, w->frame_cap);
	w->value = rr_alloc(RR_MEM_MISC, c->message_bytes);
	w->slots = rr_alloc(RR_MEM_MISC, (size_t) w->slot_cap * sizeof(slot_t));

	if (w->frame == NULL || w->value == NULL || w->slots == NULL) {
		return RR_ERR_NOMEM;
	}

	bench_data_value(c->seed, index, w->value + BENCH_PUB_HEADER_BYTES,
	                 c->message_bytes - BENCH_PUB_HEADER_BYTES);

	rr_status_t st = rr_mutex_init(&w->lock);

	w->lock_ready = st == RR_OK;
	return st;
}

static void worker_free(worker_t *w)
{
	rr_free(w->frame);
	rr_free(w->value);
	rr_free(w->slots);
	rrcf_buf_free(&w->in);
}

static void stop_all(bench_publish_run_t *run)
{
	atomic_store(&run->stop, true);
	atomic_store(&run->go, true);

	for (uint32_t i = 0; i < run->started; i++) {
		if (rr_thread_join(&run->workers[i].thread, NULL) != RR_OK) {
			atomic_store(&run->failed, true);
		}
	}

	run->started = 0;
}

static void free_run(bench_publish_run_t *run)
{
	for (uint32_t i = 0; i < run->c.connections; i++) {
		worker_free(&run->workers[i]);

		if (run->workers[i].lock_ready) {
			rr_mutex_destroy(&run->workers[i].lock);
		}
	}

	rrc_options_free(run->opts);
	rr_free(run);
}

rr_status_t bench_publish_start(const bench_publish_t *c, bench_publish_run_t **out)
{
	size_t size = sizeof(bench_publish_run_t) + (size_t) c->connections * sizeof(worker_t);
	bench_publish_run_t *run = rr_zalloc(RR_MEM_MISC, 1, size);
	size_t msg_len = 0;

	*out = NULL;

	if (run == NULL) {
		return RR_ERR_NOMEM;
	}

	run->c = *c;
	run->topic_len = strlen(c->topic);
	run->timeout_ms = c->conn.timeout_ms > 0 ? c->conn.timeout_ms : TIMEOUT_DEFAULT_MS;
	run->end_us = UINT64_MAX;
	run->requests_max = c->count > 0 ? (c->count + c->batch - 1u) / c->batch : UINT64_MAX;

	rr_status_t st = bench_node_options(&c->conn, &run->opts);

	if (st == RR_OK) {
		st = message_bytes(c, &msg_len);
	}

	while (st == RR_OK && run->c.run_id == 0) {
		uint8_t raw[8];

		st = rr_crypto_random(raw, sizeof(raw));
		run->c.run_id = rr_get_le64(raw);
	}

	for (uint32_t i = 0; st == RR_OK && i < c->connections; i++) {
		st = worker_init(run, &run->workers[i], i, msg_len);
	}

	if (st == RR_OK) {
		atomic_store(&run->running, c->connections);
	}

	for (uint32_t i = 0; st == RR_OK && i < c->connections; i++) {
		st = rr_thread_create(&run->workers[i].thread, work, &run->workers[i]);
		run->started += st == RR_OK ? 1u : 0u;
	}

	if (st != RR_OK) {
		stop_all(run);
		free_run(run);
		return st;
	}

	*out = run;
	return RR_OK;
}

/* Every thread is ready: the run starts now. */
static void begin(bench_publish_run_t *run)
{
	uint64_t wall = 0;

	run->begun = true;

	if (bench_sample_take(&run->before) != RR_OK || rr_clock_realtime_us(&wall) != RR_OK) {
		atomic_store(&run->failed, true);
		atomic_store(&run->stop, true);
	}

	run->t0_us = run->before.mono_us;
	run->wall0_us = wall;
	run->end_us = run->c.duration_us > 0 ? run->t0_us + run->c.duration_us : UINT64_MAX;
	bench_interval_start(&run->iv, run->c.interval_out, run->c.interval_us, run->t0_us);
	atomic_store(&run->go, true);
}

/* Move the interval latencies of every thread into the run's interval. */
static void gather(bench_publish_run_t *run)
{
	for (uint32_t i = 0; i < run->c.connections; i++) {
		worker_t *w = &run->workers[i];

		if (rr_mutex_lock(&w->lock) != RR_OK) {
			atomic_store(&run->failed, true);
			continue;
		}

		if (bench_hist_add(&run->iv.hist, &w->iv_hist) != RR_OK) {
			atomic_store(&run->failed, true);
		}

		run->iv.errors += w->iv_errors;
		memset(&w->iv_hist, 0, sizeof(w->iv_hist));
		w->iv_errors = 0;

		if (rr_mutex_unlock(&w->lock) != RR_OK) {
			atomic_store(&run->failed, true);
		}
	}
}

bool bench_publish_poll(bench_publish_run_t *run)
{
	uint64_t now = 0;

	if (!run->begun) {
		uint32_t refused = atomic_load(&run->refused);

		if (atomic_load(&run->ready) + refused < run->c.connections) {
			return false;
		}

		if (refused > 0) {
			run->begun = true;
			atomic_store(&run->stop, true);
			atomic_store(&run->go, true);
		} else {
			begin(run);
		}
	}

	if (run->iv.out != NULL && now_us(run, &now) && now >= run->iv.due_us) {
		gather(run);
		bench_interval_tick(&run->iv, now);
	}

	return atomic_load(&run->running) == 0;
}

static bool add_counts(bench_report_t *r, const worker_t *w)
{
	bench_pub_report_t *p = &r->pub;

	r->messages += w->messages;
	r->transactions += w->transactions;
	p->requests += w->pub.requests;
	p->errors += w->pub.errors;
	p->conflicts += w->pub.conflicts;
	p->redirects += w->pub.redirects;
	p->window_full += w->pub.window_full;
	p->drain_us = w->pub.drain_us > p->drain_us ? w->pub.drain_us : p->drain_us;
	return bench_hist_add(&r->latency, &w->hist) == RR_OK;
}

rr_status_t bench_publish_finish(bench_publish_run_t *run, bench_report_t *r)
{
	bench_sample_t after;
	rrc_status_t first = RRC_OK;
	int server_error = 0;

	for (uint32_t i = 0; i < run->started; i++) {
		if (rr_thread_join(&run->workers[i].thread, NULL) != RR_OK) {
			atomic_store(&run->failed, true);
		}
	}

	run->started = 0;

	rr_status_t st = bench_sample_take(&after);

	memset(r, 0, sizeof(*r));

	if (st == RR_OK && !run->begun) {
		run->before = after;
	}

	for (uint32_t i = 0; st == RR_OK && i < run->c.connections; i++) {
		const worker_t *w = &run->workers[i];

		if (!add_counts(r, w)) {
			st = RR_ERR_LIMIT;
		}

		if (first == RRC_OK && w->first_error != RRC_OK) {
			first = w->first_error;
			server_error = w->first_server_error;
		}
	}

	if (st == RR_OK) {
		if (run->iv.out != NULL) {
			gather(run);
			bench_interval_end(&run->iv, after.mono_us);
		}

		const bench_publish_t *c = &run->c;

		r->pub.connections = c->connections;
		r->pub.batch = c->batch;
		r->pub.txn = c->txn ? 1u : 0u;
		r->pub.ack_none = c->ack_none ? 1u : 0u;
		r->pub.message_size = c->message_bytes;
		r->pub.library = c->library ? 1u : 0u;
		bench_report_add(r, &run->before, &after);
	}

	if (st == RR_OK && atomic_load(&run->failed)) {
		st = RR_ERR_IO;
	}

	uint32_t refused = atomic_load(&run->refused);

	if (refused > 0) {
		fprintf(stderr, "rr_bench: %u of %u connections could not start, the first with: ",
		        (unsigned) refused, (unsigned) run->c.connections);

		if (first == RRC_ERR_SERVER) {
			fprintf(stderr, "server error code %d (%s)\n", server_error,
			        rrc_server_strerror(server_error));
		} else {
			fprintf(stderr, "%s\n", rrc_strerror(first));
		}

		free_run(run);
		return st == RR_OK ? RR_ERR_IO : st;
	}

	if (first == RRC_ERR_SERVER) {
		fprintf(stderr,
		        "rr_bench: %" PRIu64 " of %" PRIu64
		        " requests failed, the first with server error code %d (%s)\n",
		        r->pub.errors, r->pub.requests, server_error, rrc_server_strerror(server_error));
	} else if (first != RRC_OK) {
		fprintf(stderr,
		        "rr_bench: %" PRIu64 " of %" PRIu64 " requests failed, the first with: %s\n",
		        r->pub.errors, r->pub.requests,
		        first == RRC_ERR_REDIRECTS ? "a REDIRECT: the leader moved during the run"
		                                   : rrc_strerror(first));
	}

	if (r->pub.conflicts > 0) {
		fprintf(stderr,
		        "rr_bench: %" PRIu64 " messages had an id the topic already held: another run "
		        "with the same run id\n",
		        r->pub.conflicts);
	}

	free_run(run);
	return st;
}
