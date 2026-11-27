#include <string.h>

#include "core/mem.h"
#include "storage/topic_reader.h"
#include "storage_segment_internal.h"

typedef struct part {
	rr_file_t file;
	rr_file_header_t hdr;
	rr_aead_t *aead;
	rr_block_scan_t scan;
	bool scan_ready;
	bool in_block;
	rr_block_header_t bh;
	const uint8_t *records;
	size_t records_len;
	size_t pos;
	uint32_t idx;
	bool has_head;
	rr_record_t head;
	size_t head_used;
} part_t;

struct rr_topic_reader {
	part_t *parts;
	uint32_t count;
	uint64_t from_seq;
	bool pending;
	uint32_t pending_part;
	uint32_t peeked_part;
};

static void part_close(part_t *p)
{
	if (p->scan_ready) {
		rr_block_scan_free(&p->scan);
	}

	rr_file_close(&p->file);
	rr_aead_destroy(p->aead);
}

static rr_status_t part_open(part_t *p, const char *path, const uint8_t *kek)
{
	p->file.fd = -1;

	rr_status_t st = rr_file_open(path, RR_FILE_READ, &p->file);

	if (st == RR_OK) {
		st = rr_block_load_header(&p->file, kek, &p->hdr, &p->aead);
	}

	if (st == RR_OK) {
		st = rr_block_scan_init(&p->scan, &p->file, &p->hdr, p->aead, rr_segment_check_records,
		                        RR_MEM_SEGMENT);
		p->scan_ready = st == RR_OK;
	}

	return st;
}

/* Next block of the file. *got is false at the end of what is complete on disk right now. */
static rr_status_t part_next_block(part_t *p, bool *got)
{
	for (int attempt = 0; attempt < 2; attempt++) {
		rr_scan_result_t res;
		rr_status_t st = rr_block_scan_next(&p->scan, &res, &p->bh, &p->records, &p->records_len);

		if (st != RR_OK) {
			return st;
		}

		if (res == RR_SCAN_BLOCK) {
			p->in_block = true;
			p->pos = 0;
			p->idx = 0;
			*got = true;
			return RR_OK;
		}

		uint64_t size = 0;

		st = rr_file_size(&p->file, &size);

		if (st != RR_OK) {
			return st;
		}

		if (size == p->scan.file_size) {
			break;
		}

		p->scan.file_size = size;
	}

	*got = false;
	return RR_OK;
}

/* Make head the first message at or above from_seq, or clear has_head when none is ready. */
static rr_status_t part_fill(part_t *p, uint64_t from_seq)
{
	while (!p->has_head) {
		if (!p->in_block || p->idx >= p->bh.record_count) {
			bool got = false;
			rr_status_t st = part_next_block(p, &got);

			if (st != RR_OK) {
				return st;
			}

			if (!got) {
				p->in_block = false;
				return RR_OK;
			}
		}

		if (rr_record_decode(p->records + p->pos, p->records_len - p->pos, &p->head,
		                     &p->head_used) != RR_OK) {
			return RR_ERR_CORRUPT;
		}

		if (p->bh.base_seq + p->head.seq_delta >= from_seq) {
			p->has_head = true;
		} else {
			p->pos += p->head_used;
			p->idx++;
		}
	}

	return RR_OK;
}

static void part_advance(part_t *p)
{
	p->pos += p->head_used;
	p->idx++;
	p->has_head = false;
}

rr_status_t rr_topic_reader_open(const char *const *paths, uint32_t count, const uint8_t *kek,
                                 uint64_t from_seq, rr_topic_reader_t **out)
{
	if (paths == NULL || count == 0 || out == NULL) {
		return RR_ERR_INVALID;
	}

	rr_topic_reader_t *r = RR_NEW(RR_MEM_SEGMENT, rr_topic_reader_t);

	if (r == NULL) {
		return RR_ERR_NOMEM;
	}

	r->parts = rr_zalloc(RR_MEM_SEGMENT, count, sizeof(*r->parts));

	if (r->parts == NULL) {
		rr_free(r);
		return RR_ERR_NOMEM;
	}

	r->count = count;
	r->from_seq = from_seq;

	for (uint32_t i = 0; i < count; i++) {
		r->parts[i].file.fd = -1;
	}

	rr_status_t st = RR_OK;

	for (uint32_t i = 0; i < count && st == RR_OK; i++) {
		st = part_open(&r->parts[i], paths[i], kek);
	}

	if (st != RR_OK) {
		rr_topic_reader_close(r);
		return st;
	}

	*out = r;
	return RR_OK;
}

rr_status_t rr_topic_reader_peek(rr_topic_reader_t *r, uint64_t limit_seq, rr_topic_msg_t *out,
                                 bool *got)
{
	if (r == NULL || out == NULL || got == NULL) {
		return RR_ERR_INVALID;
	}

	*got = false;

	if (r->pending) {
		part_advance(&r->parts[r->pending_part]);
		r->pending = false;
	}

	part_t *best = NULL;
	uint64_t best_seq = 0;
	uint32_t best_idx = 0;

	for (uint32_t i = 0; i < r->count; i++) {
		part_t *p = &r->parts[i];
		rr_status_t st = part_fill(p, r->from_seq);

		if (st != RR_OK) {
			return st;
		}

		if (!p->has_head) {
			continue;
		}

		uint64_t seq = p->bh.base_seq + p->head.seq_delta;

		if (best == NULL || seq < best_seq) {
			best = p;
			best_seq = seq;
			best_idx = i;
		}
	}

	if (best == NULL || best_seq >= limit_seq) {
		return RR_OK;
	}

	const rr_record_t *h = &best->head;

	out->partition = best_idx;
	out->offset = best->bh.base_offset + h->offset_delta;
	out->topic_seq = best_seq;
	out->commit_ts_us = best->bh.base_ts_us + h->ts_delta_us;
	out->schema_id = h->schema_id;
	memcpy(out->idem_key, h->idem_key, RR_IDEM_KEY_BYTES);
	out->hdr_block = h->hdr_block;
	out->hdr_block_len = h->hdr_block_len;
	out->key = h->key;
	out->key_len = h->key_len;
	out->value = h->value;
	out->value_len = h->value_len;
	r->peeked_part = best_idx;
	*got = true;
	return RR_OK;
}

rr_status_t rr_topic_reader_next(rr_topic_reader_t *r, uint64_t limit_seq, rr_topic_msg_t *out,
                                 bool *got)
{
	rr_status_t st = rr_topic_reader_peek(r, limit_seq, out, got);

	if (st == RR_OK && *got) {
		r->pending = true;
		r->pending_part = r->peeked_part;
		r->from_seq = out->topic_seq + 1;
	}

	return st;
}

void rr_topic_reader_close(rr_topic_reader_t *r)
{
	if (r == NULL) {
		return;
	}

	for (uint32_t i = 0; i < r->count; i++) {
		part_close(&r->parts[i]);
	}

	rr_free(r->parts);
	rr_free(r);
}
