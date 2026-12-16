/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "storage_segment_internal.h"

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

	if (st == RR_OK) {
		st = rr_file_pwrite(&seg->file, b->buf, total, seg->write_pos);
	}

	if (st != RR_OK) {
		seg->broken = true;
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

	memset(&b, 0, sizeof(b));
	b.buf = buf;

	for (size_t i = 0; i < count && st == RR_OK; i++) {
		st = append_one(seg, &msgs[i], &b);
	}

	rr_status_t flush_st = flush_block(seg, &b);

	if (flush_st != RR_OK) {
		return flush_st;
	}

	if (st == RR_OK) {
		*last_offset = seg->next_offset - 1;
	}

	return st;
}
