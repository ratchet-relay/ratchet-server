/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/mem.h"
#include "ratchet/storage/segment_files.h"
#include "ratchet/storage/topic_reader.h"
#include "storage_segment_internal.h"

#define PATH_BYTES 1100u

typedef struct part {
	rr_file_t file;
	rr_file_header_t hdr;
	rr_aead_t *aead;
	rr_block_scan_t scan;
	bool scan_ready;
	bool torn; /* the last scan stopped inside a block */
	bool in_block;
	rr_block_header_t bh;
	const uint8_t *records;
	size_t records_len;
	size_t pos;
	uint32_t idx;
	bool has_head;
	rr_record_t head;
	size_t head_used;
	uint32_t part_no;
} part_t;

struct rr_topic_reader {
	part_t *parts;
	uint32_t count;
	uint64_t from_seq;
	bool pending;
	uint32_t pending_part;
	uint32_t peeked_part;
	char *dir;
	uint8_t kek[RR_KEY_BYTES];
	bool encrypted;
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
static rr_status_t scan_blocks(part_t *p, bool *got)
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

		p->torn = res == RR_SCAN_TORN;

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

/*
 * The file that starts where this one ends, when it exists with a whole header. *path holds its
 * path then. A file the writer has just made, with no header yet, counts as not there.
 */
static rr_status_t next_file(const rr_topic_reader_t *r, const part_t *p, char *path, size_t cap,
                             bool *exists)
{
	rr_file_t probe;
	uint64_t size = 0;

	*exists = false;
	probe.fd = -1;

	rr_status_t st = rr_segment_file_path(r->dir, p->part_no, p->scan.next_offset, path, cap);

	if (st == RR_OK) {
		st = rr_file_open(path, RR_FILE_READ, &probe);
	}

	if (st == RR_ERR_NOT_FOUND) {
		return RR_OK;
	}

	if (st == RR_OK) {
		st = rr_file_size(&probe, &size);
	}

	rr_file_close(&probe);
	*exists = st == RR_OK && size >= RR_FILE_HEADER_BYTES;
	return st;
}

static rr_status_t part_switch(const rr_topic_reader_t *r, part_t *p, const char *path, bool *got)
{
	uint64_t base = p->scan.next_offset;
	uint32_t part_no = p->part_no;

	part_close(p);
	memset(p, 0, sizeof(*p));
	p->part_no = part_no;

	rr_status_t st = part_open(p, path, r->encrypted ? r->kek : NULL);

	if (st == RR_OK && p->hdr.base_offset != base) {
		st = RR_ERR_CORRUPT;
	}

	return st == RR_OK ? scan_blocks(p, got) : st;
}

/* The next block of the partition. At the end of a file it goes on to the next file, if any. */
static rr_status_t part_next_block(const rr_topic_reader_t *r, part_t *p, bool *got)
{
	char path[PATH_BYTES];
	bool exists = false;
	rr_status_t st = scan_blocks(p, got);

	/* With no whole block yet, next_offset names this file itself: it can have no successor. */
	if (st != RR_OK || *got || p->scan.next_offset == p->hdr.base_offset) {
		return st;
	}

	st = next_file(r, p, path, sizeof(path), &exists);

	if (st != RR_OK || !exists) {
		return st;
	}

	/* The next file exists, so the writer is done with this one: read what it added. */
	st = scan_blocks(p, got);

	if (st != RR_OK || *got) {
		return st;
	}

	if (p->torn) {
		return RR_ERR_CORRUPT;
	}

	return part_switch(r, p, path, got);
}

/* Make head the first message at or above from_seq, or clear has_head when none is ready. */
static rr_status_t part_fill(const rr_topic_reader_t *r, part_t *p, uint64_t from_seq)
{
	while (!p->has_head) {
		if (!p->in_block || p->idx >= p->bh.record_count) {
			bool got = false;
			rr_status_t st = part_next_block(r, p, &got);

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

/* Start the scan at the block that the sequence index names for from_seq, when the file has one. */
static rr_status_t seek_in_file(const rr_topic_reader_t *r, part_t *p, uint64_t base)
{
	rr_seqindex_entry_t e;
	bool found = false;
	rr_status_t st =
	    rr_segment_seek_entry(r->dir, p->part_no, base, p->scan.file_size, r->from_seq, &e, &found);

	if (st == RR_OK && found) {
		p->scan.pos = e.pos;
		p->scan.next_offset = e.base_offset;
	}

	return st;
}

/* Open the file that can hold from_seq once. RR_ERR_NOT_FOUND when retention deleted it meanwhile.
 */
static rr_status_t open_at(rr_topic_reader_t *r, uint32_t i)
{
	uint64_t base = 0;
	char path[PATH_BYTES];
	rr_status_t st = rr_segment_find(r->dir, i, r->from_seq, &base);

	if (st == RR_OK) {
		st = rr_segment_file_path(r->dir, i, base, path, sizeof(path));
	}

	if (st == RR_OK) {
		r->parts[i].part_no = i;
		st = part_open(&r->parts[i], path, r->encrypted ? r->kek : NULL);
	}

	if (st == RR_OK) {
		st = seek_in_file(r, &r->parts[i], base);
	}

	return st;
}

/* Retention deletes a file while a reader opens: look again, the list has changed. */
static rr_status_t open_first(rr_topic_reader_t *r, uint32_t i)
{
	rr_status_t st = RR_ERR_NOT_FOUND;

	for (int attempt = 0; attempt < 3 && st == RR_ERR_NOT_FOUND; attempt++) {
		part_close(&r->parts[i]);
		memset(&r->parts[i], 0, sizeof(r->parts[i]));
		r->parts[i].file.fd = -1;
		st = open_at(r, i);
	}

	return st;
}

rr_status_t rr_topic_reader_open(const char *dir, uint32_t count, const uint8_t *kek,
                                 uint64_t from_seq, rr_topic_reader_t **out)
{
	if (dir == NULL || count == 0 || out == NULL) {
		return RR_ERR_INVALID;
	}

	rr_topic_reader_t *r = RR_NEW(RR_MEM_SEGMENT, rr_topic_reader_t);

	if (r == NULL) {
		return RR_ERR_NOMEM;
	}

	size_t dir_len = strlen(dir) + 1u;

	r->parts = rr_zalloc(RR_MEM_SEGMENT, count, sizeof(*r->parts));
	r->dir = rr_alloc(RR_MEM_SEGMENT, dir_len);

	if (r->parts == NULL || r->dir == NULL) {
		rr_free(r->parts);
		rr_free(r->dir);
		rr_free(r);
		return RR_ERR_NOMEM;
	}

	memcpy(r->dir, dir, dir_len);
	r->count = count;
	r->from_seq = from_seq;
	r->encrypted = kek != NULL;

	if (kek != NULL) {
		memcpy(r->kek, kek, RR_KEY_BYTES);
	}

	for (uint32_t i = 0; i < count; i++) {
		r->parts[i].file.fd = -1;
	}

	rr_status_t st = RR_OK;

	for (uint32_t i = 0; i < count && st == RR_OK; i++) {
		st = open_first(r, i);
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
		rr_status_t st = part_fill(r, p, r->from_seq);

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
	out->payload_tag = h->payload_tag;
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

	rr_crypto_cleanse(r->kek, sizeof(r->kek));
	rr_free(r->parts);
	rr_free(r->dir);
	rr_free(r);
}
