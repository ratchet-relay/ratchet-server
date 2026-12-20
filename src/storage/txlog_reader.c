/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/mem.h"
#include "ratchet/platform/dir.h"
#include "ratchet/storage/txlog_reader.h"
#include "storage_txlog_internal.h"

/* A long walk reads block headers in chunks of this size: a guess, faster than one read each. */
#define READER_WALK_CHUNK_BYTES (1024u * 1024u)
/* A walk over fewer entries reads one header at a time. A guess. */
#define READER_WALK_MIN_ENTRIES 32u

/* Owner: one thread. */
struct rr_txlog_reader {
	char dir[TXLOG_PATH_MAX];
	uint8_t kek[RR_KEY_BYTES];
	rr_file_t file; /* the open file, fd -1 when none */
	rr_aead_t *aead;
	uint64_t first;     /* first index of the open file */
	uint64_t cur_index; /* the block at cur_off holds this index, or the file ends there */
	uint64_t cur_off;
	uint32_t group_id;
	bool encrypted;
};

typedef struct find_ctx {
	uint64_t index;
	uint64_t best;
} find_ctx_t;

rr_status_t rr_txlog_reader_open(const char *dir, uint32_t group_id, const uint8_t *kek,
                                 rr_txlog_reader_t **out)
{
	if (dir == NULL || out == NULL || strlen(dir) > TXLOG_DIR_MAX) {
		return RR_ERR_INVALID;
	}

	rr_txlog_reader_t *r = RR_NEW(RR_MEM_TXLOG, rr_txlog_reader_t);

	if (r == NULL) {
		return RR_ERR_NOMEM;
	}

	memcpy(r->dir, dir, strlen(dir) + 1);
	r->group_id = group_id;
	r->file.fd = -1;

	if (kek != NULL) {
		memcpy(r->kek, kek, RR_KEY_BYTES);
		r->encrypted = true;
	}

	*out = r;
	return RR_OK;
}

static void drop_file(rr_txlog_reader_t *r)
{
	rr_file_close(&r->file);
	rr_aead_destroy(r->aead);
	r->file.fd = -1;
	r->aead = NULL;
	r->first = 0;
}

void rr_txlog_reader_close(rr_txlog_reader_t *r)
{
	if (r == NULL) {
		return;
	}

	drop_file(r);
	rr_crypto_cleanse(r->kek, sizeof(r->kek));
	rr_free(r);
}

/* Open the file that starts at first. RR_ERR_NOT_FOUND when there is none. */
static rr_status_t open_file(rr_txlog_reader_t *r, uint64_t first)
{
	char path[TXLOG_PATH_MAX];
	rr_file_header_t hdr;

	drop_file(r);

	rr_status_t st = rr_txlog_file_path(r->dir, first, path, sizeof(path));

	if (st == RR_OK) {
		st = rr_file_open(path, RR_FILE_READ, &r->file);
	}

	if (st == RR_OK) {
		st = rr_block_load_header(&r->file, r->encrypted ? r->kek : NULL, &hdr, &r->aead);
	}

	if (st == RR_OK && (hdr.type != RR_FILE_TYPE_TXLOG || hdr.group_id != r->group_id ||
	                    hdr.base_offset != first)) {
		st = RR_ERR_CORRUPT;
	}

	if (st != RR_OK) {
		drop_file(r);
		return st;
	}

	r->first = first;
	r->cur_index = first;
	r->cur_off = RR_FILE_HEADER_BYTES;
	return RR_OK;
}

static rr_status_t find_visit(const char *name, void *ctx)
{
	find_ctx_t *f = ctx;
	uint64_t first;

	if (rr_txlog_name_parse(name, &first) && first <= f->index && first > f->best) {
		f->best = first;
	}

	return RR_OK;
}

/* Put the position at or below index in the file that holds it: the newest one not above it. */
static rr_status_t seek(rr_txlog_reader_t *r, uint64_t index)
{
	find_ctx_t f = {index, 0};
	rr_status_t st = rr_dir_list(r->dir, find_visit, &f);

	if (st != RR_OK) {
		return st;
	}

	if (f.best == 0) {
		return RR_ERR_NOT_FOUND;
	}

	if (r->file.fd >= 0 && r->first == f.best) {
		if (r->cur_index > index) {
			r->cur_index = r->first;
			r->cur_off = RR_FILE_HEADER_BYTES;
		}

		return RR_OK;
	}

	return open_file(r, f.best);
}

static bool all_zero(const uint8_t *p, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (p[i] != 0) {
			return false;
		}
	}

	return true;
}

/* The block header at the position; *end when the file ends there (no byte, or zeros). */
static rr_status_t header_at(rr_txlog_reader_t *r, uint8_t raw[RR_BLOCK_HEADER_BYTES],
                             rr_block_header_t *h, bool *end)
{
	size_t n = 0;
	rr_status_t st = rr_file_pread(&r->file, raw, RR_BLOCK_HEADER_BYTES, r->cur_off, &n);

	*end = false;

	if (st != RR_OK) {
		return st;
	}

	if (all_zero(raw, n)) {
		*end = true;
		return RR_OK;
	}

	if (n < RR_BLOCK_HEADER_BYTES || rr_block_header_decode(raw, h) != RR_OK ||
	    h->base_offset != r->cur_index || h->record_count != 1) {
		return RR_ERR_CORRUPT;
	}

	return rr_txlog_check_block_len(h);
}

/*
 * Move the position towards index over the sound block headers in chunk reads. It stops before
 * anything else (the end of the file, damage), which the header-by-header walk then handles.
 */
static rr_status_t skip_ahead(rr_txlog_reader_t *r, uint64_t index, uint8_t *chunk)
{
	for (;;) {
		size_t n = 0;
		size_t pos = 0;
		rr_status_t st = rr_file_pread(&r->file, chunk, READER_WALK_CHUNK_BYTES, r->cur_off, &n);

		if (st != RR_OK) {
			return st;
		}

		while (r->cur_index < index && pos < n && n - pos >= RR_BLOCK_HEADER_BYTES) {
			rr_block_header_t h;
			const uint8_t *raw = chunk + pos;

			if (all_zero(raw, RR_BLOCK_HEADER_BYTES) || rr_block_header_decode(raw, &h) != RR_OK ||
			    h.base_offset != r->cur_index || h.record_count != 1 ||
			    rr_txlog_check_block_len(&h) != RR_OK) {
				return RR_OK;
			}

			size_t step = RR_BLOCK_HEADER_BYTES + rr_block_tail_len(&h, r->aead != NULL);

			r->cur_off += step;
			r->cur_index++;
			pos += step;
		}

		if (r->cur_index == index || pos == 0) {
			return RR_OK;
		}
	}
}

/* Walk to the header of entry index, into the next files when one ends. */
static rr_status_t walk_to(rr_txlog_reader_t *r, uint64_t index, uint8_t raw[RR_BLOCK_HEADER_BYTES],
                           rr_block_header_t *h)
{
	uint8_t *chunk = NULL;
	rr_status_t st = RR_OK;

	for (;;) {
		bool end;

		if (index > r->cur_index && index - r->cur_index >= READER_WALK_MIN_ENTRIES) {
			if (chunk == NULL) {
				chunk = rr_alloc(RR_MEM_TXLOG, READER_WALK_CHUNK_BYTES);
			}

			if (chunk == NULL) {
				st = RR_ERR_NOMEM;
				break;
			}

			st = skip_ahead(r, index, chunk);

			if (st != RR_OK) {
				break;
			}
		}

		st = header_at(r, raw, h, &end);

		if (st != RR_OK) {
			break;
		}

		if (end) {
			/* A file that ends before its first entry has no next file to go to. */
			st = r->cur_index == r->first ? RR_ERR_NOT_FOUND : open_file(r, r->cur_index);

			if (st != RR_OK) {
				break;
			}

			continue;
		}

		if (r->cur_index == index) {
			break;
		}

		r->cur_off += RR_BLOCK_HEADER_BYTES + rr_block_tail_len(h, r->aead != NULL);
		r->cur_index++;
	}

	rr_free(chunk);
	return st;
}

rr_status_t rr_txlog_reader_read(rr_txlog_reader_t *r, uint64_t index, uint8_t *buf, size_t cap,
                                 size_t *used, rr_txlog_entry_t *out)
{
	if (r == NULL || index == 0 || used == NULL || out == NULL || (buf == NULL && cap > 0)) {
		return RR_ERR_INVALID;
	}

	*used = 0;
	rr_status_t st = RR_OK;

	if (r->file.fd < 0 || index != r->cur_index) {
		st = seek(r, index);
	}

	uint8_t raw[RR_BLOCK_HEADER_BYTES];
	rr_block_header_t h;

	if (st == RR_OK) {
		st = walk_to(r, index, raw, &h);
	}

	if (st != RR_OK) {
		return st;
	}

	size_t tail = rr_block_tail_len(&h, r->aead != NULL);
	size_t n = 0;
	size_t rec_len = 0;

	if (tail > cap) {
		*used = tail;
		return RR_ERR_INVALID;
	}

	st = rr_file_pread(&r->file, buf, tail, r->cur_off + RR_BLOCK_HEADER_BYTES, &n);

	if (st == RR_OK && n < tail) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		st = rr_block_open(&h, raw, r->aead, buf, &rec_len);
	}

	if (st == RR_OK && (rr_txlog_entry_decode(buf, rec_len, out) != RR_OK ||
	                    out->group_id != r->group_id || h.base_seq == 0)) {
		st = RR_ERR_CORRUPT;
	}

	if (st != RR_OK) {
		return st;
	}

	out->index = index;
	out->term = h.base_seq;
	*used = tail;
	r->cur_index = index + 1;
	r->cur_off += RR_BLOCK_HEADER_BYTES + tail;
	return RR_OK;
}
