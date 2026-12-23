/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/frame.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/storage/segment_files.h"
#include "ratchet/storage/topic_reader.h"
#include "server_deliver_internal.h"

/* Room kept free in the frame buffer for the head of one more entry. */
#define BUF_MIN_BYTES 4096u

/* The fields that both threads read and write, behind the mutex. */
typedef struct delivery_ctl {
	bool active;
	bool paused;    /* rr_delivery_pause: nothing new is sent, ACKs are still taken */
	uint32_t epoch; /* changes at each activation: the client loop starts again */
	uint32_t generation;
	uint64_t start;    /* the cursor at activation */
	uint64_t hw;       /* sequences up to here were sent before: they carry the redelivered flag */
	uint64_t acked;    /* the highest sequence the client acked */
	uint64_t sent;     /* the highest sequence sent */
	uint16_t end_code; /* not 0: send one ERROR frame with this code, then stop */
	bool end_taken;    /* the client loop took that ERROR frame to send */
} delivery_ctl_t;

struct rr_delivery {
	_Atomic uint32_t refs;
	rr_mutex_t mu;
	delivery_ctl_t ctl;

	/* Fixed at create. */
	uint32_t subscription_id;
	uint8_t form;
	uint32_t batch_max_messages;
	uint32_t batch_max_bytes;
	uint32_t window;
	uint32_t part_count;
	char *dir;
	uint8_t kek[RR_KEY_BYTES];
	bool encrypted;
	rr_topic_marks_t *marks;

	/* The client loop only. */
	uint32_t my_epoch;
	rr_topic_reader_t *reader;
	uint64_t position; /* the last sequence sent in this epoch */
	uint64_t prev_ts;  /* the commit time of the last message sent, when has_prev */
	bool has_prev;
	bool dead;
	uint8_t *buf;
	size_t cap;
};

rr_status_t rr_delivery_create(const rr_delivery_cfg_t *cfg, rr_delivery_t **out)
{
	if (cfg == NULL || out == NULL || cfg->part_count == 0 || cfg->dir == NULL ||
	    cfg->marks == NULL || cfg->window_messages == 0 || cfg->batch_max_messages == 0 ||
	    cfg->batch_max_bytes == 0) {
		return RR_ERR_INVALID;
	}

	rr_delivery_t *d = RR_NEW(RR_MEM_DELIVERY, rr_delivery_t);

	if (d == NULL) {
		return RR_ERR_NOMEM;
	}

	size_t dir_len = strlen(cfg->dir) + 1u;

	d->dir = rr_alloc(RR_MEM_DELIVERY, dir_len);

	if (d->dir == NULL || rr_mutex_init(&d->mu) != RR_OK) {
		rr_free(d->dir);
		rr_free(d);
		return RR_ERR_NOMEM;
	}

	memcpy(d->dir, cfg->dir, dir_len);

	d->subscription_id = cfg->subscription_id;
	d->form = cfg->form;
	d->batch_max_messages = cfg->batch_max_messages;
	d->batch_max_bytes = cfg->batch_max_bytes;
	d->window = cfg->window_messages;
	d->part_count = cfg->part_count;
	d->marks = cfg->marks;
	rr_topic_marks_retain(d->marks);
	d->encrypted = cfg->kek != NULL;

	if (cfg->kek != NULL) {
		memcpy(d->kek, cfg->kek, RR_KEY_BYTES);
	}

	atomic_init(&d->refs, 1u);
	*out = d;
	return RR_OK;
}

void rr_delivery_retain(rr_delivery_t *d)
{
	atomic_fetch_add_explicit(&d->refs, 1u, memory_order_relaxed);
}

void rr_delivery_release(rr_delivery_t *d)
{
	if (d == NULL || atomic_fetch_sub_explicit(&d->refs, 1u, memory_order_acq_rel) != 1u) {
		return;
	}

	rr_topic_reader_close(d->reader);
	rr_topic_marks_release(d->marks);
	rr_mutex_destroy(&d->mu);
	rr_crypto_cleanse(d->kek, sizeof(d->kek));
	rr_free(d->dir);
	rr_free(d->buf);
	rr_free(d);
}

static bool lock(rr_delivery_t *d)
{
	return rr_mutex_lock(&d->mu) == RR_OK;
}

static void unlock(rr_delivery_t *d)
{
	rr_status_t st = rr_mutex_unlock(&d->mu);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot unlock a delivery, status %d", (int) st);
	}
}

void rr_delivery_activate(rr_delivery_t *d, uint32_t generation, uint64_t cursor,
                          uint64_t redeliver_below)
{
	/* A cursor of 0 has taken nothing: it starts at the first message that is left. */
	uint64_t first = atomic_load_explicit(&d->marks->first, memory_order_acquire);

	if (cursor == 0 && first > 1u) {
		cursor = first - 1u;
	}

	if (!lock(d)) {
		return;
	}

	d->ctl.active = true;
	d->ctl.epoch++;
	d->ctl.generation = generation;
	d->ctl.start = cursor;
	d->ctl.hw = redeliver_below;
	d->ctl.acked = cursor;
	d->ctl.sent = cursor;
	unlock(d);
}

void rr_delivery_deactivate(rr_delivery_t *d)
{
	if (!lock(d)) {
		return;
	}

	d->ctl.active = false;
	unlock(d);
}

void rr_delivery_pause(rr_delivery_t *d)
{
	if (!lock(d)) {
		return;
	}

	d->ctl.paused = true;
	unlock(d);
}

bool rr_delivery_unacked(rr_delivery_t *d)
{
	bool unacked = false;

	if (lock(d)) {
		unacked = d->ctl.active && d->ctl.sent > d->ctl.acked;
		unlock(d);
	}

	return unacked;
}

bool rr_delivery_end_taken(rr_delivery_t *d)
{
	bool taken = false;

	if (lock(d)) {
		taken = d->ctl.end_taken;
		unlock(d);
	}

	return taken;
}

void rr_delivery_end(rr_delivery_t *d, uint16_t code)
{
	if (!lock(d)) {
		return;
	}

	d->ctl.end_code = code;
	d->ctl.active = false;
	unlock(d);
}

uint64_t rr_delivery_first(const rr_delivery_t *d)
{
	return atomic_load_explicit(&d->marks->first, memory_order_acquire);
}

bool rr_delivery_is_active(rr_delivery_t *d)
{
	bool active = false;

	if (lock(d)) {
		active = d->ctl.active;
		unlock(d);
	}

	return active;
}

rr_status_t rr_delivery_ack(rr_delivery_t *d, uint32_t generation, uint64_t seq)
{
	rr_status_t st = RR_OK;

	if (!lock(d)) {
		return RR_ERR_IO;
	}

	if (!d->ctl.active || generation != d->ctl.generation) {
		st = RR_ERR_CONFLICT;
	} else if (seq > d->ctl.sent) {
		st = RR_ERR_INVALID;
	} else if (seq > d->ctl.acked) {
		d->ctl.acked = seq;
	}

	unlock(d);
	return st;
}

uint64_t rr_delivery_sent(rr_delivery_t *d, uint32_t *generation)
{
	uint64_t sent = 0;

	*generation = 0;

	if (lock(d)) {
		*generation = d->ctl.generation;
		sent = d->ctl.active ? d->ctl.sent : 0;
		unlock(d);
	}

	return sent;
}

static bool reserve(rr_delivery_t *d, size_t need)
{
	if (need <= d->cap) {
		return true;
	}

	size_t cap = d->cap == 0 ? BUF_MIN_BYTES : d->cap;

	while (cap < need) {
		cap *= 2u;
	}

	uint8_t *p = rr_realloc(RR_MEM_DELIVERY, d->buf, cap);

	if (p == NULL) {
		return false;
	}

	d->buf = p;
	d->cap = cap;
	return true;
}

/* Start reading after the position. One message before it tells whether the next one starts a txn.
 */
static rr_status_t open_reader(rr_delivery_t *d, uint64_t visible)
{
	rr_topic_msg_t m;
	bool got = false;
	rr_status_t st = rr_topic_reader_open(d->dir, d->part_count, d->encrypted ? d->kek : NULL,
	                                      d->position > 0 ? d->position : 1u, &d->reader);

	d->has_prev = false;

	if (st != RR_OK || d->position == 0) {
		return st;
	}

	/* The message before the position can be gone (retention): look first, step over it only if so.
	 */
	st = rr_topic_reader_peek(d->reader, visible, &m, &got);

	if (st == RR_OK && got && m.topic_seq == d->position) {
		d->prev_ts = m.commit_ts_us;
		d->has_prev = true;
		st = rr_topic_reader_next(d->reader, visible, &m, &got);
	}

	return st;
}

static void start_epoch(rr_delivery_t *d, const delivery_ctl_t *c)
{
	rr_topic_reader_close(d->reader);
	d->reader = NULL;
	d->position = c->start;
	d->has_prev = false;
	d->my_epoch = c->epoch;
}

static void seal(rr_delivery_t *d, uint8_t type, size_t body_len)
{
	rr_net_frame_header_encode(d->buf, type, d->buf + RR_NET_FRAME_HEADER_BYTES,
	                           (uint32_t) body_len);
}

/* A read failed or the cursor is behind retention. One ERROR frame, then the delivery stops. */
static bool fail_frame(rr_delivery_t *d, uint16_t code, const uint8_t **frame, size_t *len)
{
	rr_net_error_t e = {0, code};

	d->dead = true;

	if (!reserve(d, RR_NET_FRAME_HEADER_BYTES + RR_NET_ERROR_BYTES)) {
		return false;
	}

	rr_net_error_encode(&e, d->buf + RR_NET_FRAME_HEADER_BYTES);
	seal(d, RR_NET_FRAME_ERROR, RR_NET_ERROR_BYTES);
	*frame = d->buf;
	*len = RR_NET_FRAME_HEADER_BYTES + RR_NET_ERROR_BYTES;
	return true;
}

typedef struct entry_ref {
	size_t off; /* where the head of the last entry starts in the buffer */
	uint64_t seq;
	uint64_t ts;
	uint8_t flags;
	bool redelivered;
} entry_ref_t;

static size_t head_bytes(const rr_delivery_t *d)
{
	return d->form == RR_NET_SUB_MESSAGE ? RR_NET_MESSAGE_FIXED : RR_NET_BATCH_ENTRY_FIXED;
}

/* Write the head of an entry. The record follows it. */
static void put_head(const rr_delivery_t *d, uint32_t generation, const entry_ref_t *e,
                     uint8_t *out)
{
	if (d->form == RR_NET_SUB_MESSAGE) {
		rr_net_message_t h = {0};

		h.subscription_id = d->subscription_id;
		h.generation = generation;
		h.flags = (uint8_t) (e->flags | (e->redelivered ? RR_NET_DELIVER_REDELIVERED : 0u));
		h.delivery_count = e->redelivered ? 2u : 1u;
		h.sequence = e->seq;
		h.commit_time_us = e->ts;
		rr_net_message_head_encode(&h, out);
	} else {
		rr_net_batch_entry_t h = {0};

		h.sequence = e->seq;
		h.commit_time_us = e->ts;
		h.flags = (uint8_t) (e->flags | (e->redelivered ? RR_NET_DELIVER_REDELIVERED : 0u));
		rr_net_batch_entry_head_encode(&h, out);
	}
}

static void fill_record(const rr_topic_msg_t *m, rr_record_t *rec)
{
	memset(rec, 0, sizeof(*rec));
	memcpy(rec->idem_key, m->idem_key, RR_IDEM_KEY_BYTES);
	rec->payload_tag = m->payload_tag;
	rec->hdr_block = m->hdr_block;
	rec->hdr_block_len = m->hdr_block_len;
	rec->key = m->key;
	rec->key_len = m->key_len;
	rec->value = m->value;
	rec->value_len = m->value_len;
}

static rr_status_t put_record(const rr_topic_msg_t *m, uint8_t *out, size_t cap, size_t *len)
{
	rr_record_t rec;

	fill_record(m, &rec);
	return rr_record_encode(&rec, out, cap, len);
}

static rr_status_t record_size(const rr_topic_msg_t *m, size_t *size)
{
	rr_record_t rec;

	fill_record(m, &rec);
	return rr_record_size(&rec, size);
}

/* The message after the last entry is known: set the last-of-transaction flag when it differs. */
static void settle_last(const rr_delivery_t *d, uint32_t generation, entry_ref_t *last,
                        const rr_topic_msg_t *next, bool got_next)
{
	if (!got_next || next->commit_ts_us != last->ts) {
		last->flags |= RR_NET_DELIVER_TXN_LAST;
		put_head(d, generation, last, d->buf + last->off);
	}
}

static void finish_batch_head(const rr_delivery_t *d, uint32_t generation, size_t count,
                              const entry_ref_t *first, uint8_t *out)
{
	rr_net_batch_t h = {0};

	h.subscription_id = d->subscription_id;
	h.generation = generation;
	h.flags = first->redelivered ? RR_NET_DELIVER_REDELIVERED : 0u;
	h.delivery_count = first->redelivered ? 2u : 1u;
	h.first_sequence = first->seq;
	h.count = (uint32_t) count;
	rr_net_batch_head_encode(&h, out);
}

static bool build(rr_delivery_t *d, const delivery_ctl_t *c, uint64_t visible,
                  const uint8_t **frame, size_t *len)
{
	size_t room = d->window - (size_t) (d->position - c->acked);
	size_t max_msgs = d->batch_max_messages < room ? d->batch_max_messages : room;
	size_t pos =
	    RR_NET_FRAME_HEADER_BYTES + (d->form == RR_NET_SUB_MESSAGE ? 0 : RR_NET_BATCH_FIXED);
	size_t head = head_bytes(d);
	size_t count = 0;
	entry_ref_t first = {0};
	entry_ref_t last = {0};
	bool settled = true;

	while (count < max_msgs) {
		rr_topic_msg_t cur;
		bool got = false;
		size_t rsize = 0;

		if (rr_topic_reader_peek(d->reader, visible, &cur, &got) != RR_OK) {
			return fail_frame(d, RR_NET_ERR_INTERNAL, frame, len);
		}

		if (!settled) {
			settle_last(d, c->generation, &last, &cur, got);
			settled = true;
		}

		if (!got) {
			break;
		}

		if (record_size(&cur, &rsize) != RR_OK) {
			return fail_frame(d, RR_NET_ERR_INTERNAL, frame, len);
		}

		/* A message above the byte limit goes alone. */
		if (count > 0 && pos - RR_NET_FRAME_HEADER_BYTES + head + rsize > d->batch_max_bytes) {
			break;
		}

		/* The messages already read are gone from the reader: they go out as a shorter batch. */
		if (!reserve(d, pos + head + rsize + BUF_MIN_BYTES)) {
			if (count == 0) {
				return false;
			}

			break;
		}

		size_t used = 0;
		entry_ref_t e = {pos, cur.topic_seq, cur.commit_ts_us,
		                 !d->has_prev || cur.commit_ts_us != d->prev_ts ? RR_NET_DELIVER_TXN_FIRST
		                                                                : 0u,
		                 cur.topic_seq <= c->hw};

		put_head(d, c->generation, &e, d->buf + pos);

		if (put_record(&cur, d->buf + pos + head, d->cap - pos - head, &used) != RR_OK) {
			return fail_frame(d, RR_NET_ERR_INTERNAL, frame, len);
		}

		bool consumed = false;

		if (rr_topic_reader_next(d->reader, visible, &cur, &consumed) != RR_OK || !consumed) {
			return fail_frame(d, RR_NET_ERR_INTERNAL, frame, len);
		}

		first = count == 0 ? e : first;
		last = e;
		settled = false;
		pos += head + used;
		d->prev_ts = e.ts;
		d->has_prev = true;
		count++;
	}

	if (count == 0) {
		return false;
	}

	if (!settled) {
		rr_topic_msg_t next;
		bool got_next = false;

		if (rr_topic_reader_peek(d->reader, visible, &next, &got_next) != RR_OK) {
			return fail_frame(d, RR_NET_ERR_INTERNAL, frame, len);
		}

		settle_last(d, c->generation, &last, &next, got_next);
	}

	if (d->form == RR_NET_SUB_BATCH) {
		finish_batch_head(d, c->generation, count, &first, d->buf + RR_NET_FRAME_HEADER_BYTES);
	}

	seal(d, d->form == RR_NET_SUB_MESSAGE ? RR_NET_FRAME_MESSAGE : RR_NET_FRAME_BATCH,
	     pos - RR_NET_FRAME_HEADER_BYTES);
	d->position = last.seq;

	if (lock(d)) {
		if (d->ctl.epoch == d->my_epoch && last.seq > d->ctl.sent) {
			d->ctl.sent = last.seq;
		}

		unlock(d);
	}

	*frame = d->buf;
	*len = pos;
	return true;
}

/* The sequence to open a reader at so that it meets every message at or above ts_us. 0: none. */
static rr_status_t time_start(const rr_delivery_t *d, uint64_t ts_us, uint64_t *from)
{
	rr_status_t st = RR_OK;

	*from = 0;

	for (uint32_t part = 0; st == RR_OK && part < d->part_count; part++) {
		uint64_t seq = 0;
		bool has = false;

		st = rr_segment_time_hint(d->dir, part, ts_us, &seq, &has);

		if (st == RR_OK && has && (*from == 0 || seq < *from)) {
			*from = seq;
		}
	}

	return st;
}

rr_status_t rr_delivery_find_time(rr_delivery_t *d, uint64_t ts_us, uint64_t *seq)
{
	rr_topic_reader_t *r = NULL;
	uint64_t limit = atomic_load_explicit(&d->marks->visible, memory_order_acquire);
	uint64_t from = 0;
	rr_status_t st = RR_ERR_NOT_FOUND;

	*seq = 0;

	/* Retention can delete a file while the hint reads it: look again. */
	for (int attempt = 0; attempt < 3 && st == RR_ERR_NOT_FOUND; attempt++) {
		st = time_start(d, ts_us, &from);
	}

	if (st == RR_OK && from == 0) {
		return RR_OK;
	}

	if (st == RR_OK) {
		st = rr_topic_reader_open(d->dir, d->part_count, d->encrypted ? d->kek : NULL, from, &r);
	}

	while (st == RR_OK) {
		rr_topic_msg_t m;
		bool got = false;

		st = rr_topic_reader_next(r, limit, &m, &got);

		if (st != RR_OK || !got) {
			break;
		}

		if (m.commit_ts_us >= ts_us) {
			*seq = m.topic_seq;
			break;
		}
	}

	rr_topic_reader_close(r);
	return st;
}

bool rr_delivery_next(rr_delivery_t *d, const uint8_t **frame, size_t *len)
{
	delivery_ctl_t c;

	if (d->dead || !lock(d)) {
		return false;
	}

	d->ctl.end_taken = d->ctl.end_code != 0;
	c = d->ctl;
	unlock(d);

	if (c.end_code != 0) {
		return fail_frame(d, c.end_code, frame, len);
	}

	if (!c.active || c.paused) {
		return false;
	}

	if (c.epoch != d->my_epoch) {
		start_epoch(d, &c);
	}

	if (d->position + 1u < rr_delivery_first(d)) {
		RR_LOG_WARN("a subscription is behind retention and is closed (subscription = %u)",
		            (unsigned) d->subscription_id);
		return fail_frame(d, RR_NET_ERR_CURSOR_BEHIND_RETENTION, frame, len);
	}

	uint64_t visible = atomic_load_explicit(&d->marks->visible, memory_order_acquire);

	if (d->position - c.acked >= d->window || d->position + 1u >= visible) {
		return false;
	}

	if (d->reader == NULL && open_reader(d, visible) != RR_OK) {
		RR_LOG_ERROR("cannot open a topic for delivery (subscription = %u)",
		             (unsigned) d->subscription_id);
		return fail_frame(d, RR_NET_ERR_INTERNAL, frame, len);
	}

	return build(d, &c, visible, frame, len);
}

bool rr_delivery_over(const rr_delivery_t *d)
{
	return d->dead;
}
