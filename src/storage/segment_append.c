/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#ifdef RR_TEST_HOOKS
#include <stdatomic.h>

#include "ratchet/storage/storage_test.h"
#endif

#include "storage_segment_internal.h"

#ifdef RR_TEST_HOOKS
static _Atomic unsigned test_fail_nth;
static _Atomic int test_fail_st;

void rr_storage_test_segment_fail(unsigned nth, rr_status_t st)
{
	atomic_store(&test_fail_st, (int) st);
	atomic_store(&test_fail_nth, nth);
}

rr_status_t rr_segment_test_fail_now(void)
{
	unsigned n = atomic_load(&test_fail_nth);

	while (n != 0) {
		if (atomic_compare_exchange_weak(&test_fail_nth, &n, n - 1)) {
			return n == 1 ? (rr_status_t) atomic_load(&test_fail_st) : RR_OK;
		}
	}

	return RR_OK;
}
#endif

/* The state of a segment at the start of an append, to go back to when the disk is full. */
typedef struct append_mark {
	uint64_t write_pos;
	uint64_t next_offset;
	uint64_t last_seq;
	uint64_t last_ts;
	size_t index_count;
	bool has_last;
	bool dirty;
} append_mark_t;

typedef struct block_state {
	uint8_t *buf;
	size_t used;
	uint32_t count;
	uint64_t base_seq;
	uint64_t base_ts;
} block_state_t;

static rr_status_t flush_block(rr_segment_t *seg, block_state_t *b)
{
	if (seg->broken) {
		return RR_ERR_IO;
	}

	if (b->count == 0) {
		return RR_OK;
	}

	rr_block_header_t h;
	size_t total;

	memset(&h, 0, sizeof(h));
	h.record_count = b->count;
	h.base_offset = seg->next_offset;
	h.base_seq = b->base_seq;
	h.base_ts_us = b->base_ts;
	h.codec = RR_BLOCK_CODEC_NONE;

	rr_status_t st = rr_block_seal(&h, seg->aead, b->buf, b->used, &total);

#ifdef RR_TEST_HOOKS
	if (st == RR_OK) {
		st = rr_segment_test_fail_now();
	}
#endif

	if (st == RR_OK) {
		st = rr_file_pwrite(&seg->file, b->buf, total, seg->write_pos);
	}

	/* A full disk: the caller cuts the file back to where the append started. */
	if (st != RR_OK && st != RR_ERR_NOSPACE) {
		seg->broken = true;
	}

	if (st != RR_OK) {
		return st;
	}

	rr_segment_seqindex_push(seg, &h, seg->write_pos);
	seg->write_pos += total;
	seg->next_offset += b->count;
	seg->dirty = true;
	b->used = 0;
	b->count = 0;
	return RR_OK;
}

static rr_status_t append_one(rr_segment_t *seg, const rr_message_view_t *m, block_state_t *b)
{
	if (seg->has_last && (m->topic_seq <= seg->last_seq || m->commit_ts_us < seg->last_ts)) {
		return RR_ERR_INVALID;
	}

	rr_record_t r;
	size_t size;

	memset(&r, 0, sizeof(r));
	r.payload_tag = m->payload_tag;
	memcpy(r.idem_key, m->idem_key, RR_IDEM_KEY_BYTES);
	r.hdr_block = m->hdr_block;
	r.hdr_block_len = m->hdr_block_len;
	r.key = m->key;
	r.key_len = m->key_len;
	r.value = m->value;
	r.value_len = m->value_len;

	rr_status_t st = rr_record_size(&r, &size);

	if (st != RR_OK) {
		return st;
	}

	if (b->count > 0) {
		int deltas_fit =
		    m->topic_seq - b->base_seq <= UINT32_MAX && m->commit_ts_us - b->base_ts <= UINT32_MAX;

		if (!deltas_fit || b->used + size > seg->rec_cap) {
			st = flush_block(seg, b);

			if (st != RR_OK) {
				return st;
			}
		}
	}

	if (b->count == 0) {
		b->base_seq = m->topic_seq;
		b->base_ts = m->commit_ts_us;
	}

	r.offset_delta = b->count;
	r.seq_delta = (uint32_t) (m->topic_seq - b->base_seq);
	r.ts_delta_us = (uint32_t) (m->commit_ts_us - b->base_ts);

	size_t written;

	st = rr_record_encode(&r, b->buf + RR_BLOCK_HEADER_BYTES + b->used,
	                      RR_SEGMENT_RECORD_MAX_BYTES - b->used, &written);

	if (st != RR_OK) {
		return st;
	}

	b->used += written;
	b->count++;
	seg->last_seq = m->topic_seq;
	seg->last_ts = m->commit_ts_us;
	seg->has_last = true;
	return RR_OK;
}

/* Undo every block the append wrote. A failed cut leaves bytes nobody accounts for: broken. */
static rr_status_t cut_back(rr_segment_t *seg, const append_mark_t *at)
{
	if (rr_file_truncate(&seg->file, at->write_pos) != RR_OK) {
		seg->broken = true;
		return RR_ERR_IO;
	}

	seg->write_pos = at->write_pos;
	seg->next_offset = at->next_offset;
	seg->last_seq = at->last_seq;
	seg->last_ts = at->last_ts;
	seg->index_count = seg->index_count < at->index_count ? seg->index_count : at->index_count;
	seg->has_last = at->has_last;
	seg->dirty = at->dirty;
	return RR_ERR_NOSPACE;
}

rr_status_t rr_segment_append_batch(rr_segment_t *seg, uint8_t *buf, const rr_message_view_t *msgs,
                                    size_t count, rr_offset_t *last_offset)
{
	if (seg->broken) {
		return RR_ERR_IO;
	}

	if (buf == NULL || msgs == NULL || count == 0 || last_offset == NULL) {
		return RR_ERR_INVALID;
	}

	block_state_t b;
	rr_status_t st = RR_OK;
	append_mark_t at = {.write_pos = seg->write_pos,
	                    .next_offset = seg->next_offset,
	                    .last_seq = seg->last_seq,
	                    .last_ts = seg->last_ts,
	                    .index_count = seg->index_count,
	                    .has_last = seg->has_last,
	                    .dirty = seg->dirty};

	memset(&b, 0, sizeof(b));
	b.buf = buf;

	for (size_t i = 0; i < count && st == RR_OK; i++) {
		st = append_one(seg, &msgs[i], &b);
	}

	rr_status_t flush_st = st == RR_ERR_NOSPACE ? st : flush_block(seg, &b);

	if (flush_st == RR_ERR_NOSPACE) {
		return cut_back(seg, &at);
	}

	if (flush_st != RR_OK) {
		return flush_st;
	}

	if (st == RR_OK) {
		*last_offset = seg->next_offset - 1;
	}

	return st;
}
