/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/mem.h"
#include "storage_txlog_internal.h"

/* The last file whose first index is not above index. */
static size_t find_file(const rr_txlog_t *log, uint64_t index)
{
	size_t lo = 0;
	size_t hi = log->nfiles;

	while (hi - lo > 1) {
		size_t mid = lo + (hi - lo) / 2;

		if (log->files[mid].first_index <= index) {
			lo = mid;
		} else {
			hi = mid;
		}
	}

	return lo;
}

static rr_status_t ensure_buf(rr_txlog_buf_t *buf, size_t need)
{
	if (buf->cap >= need) {
		return RR_OK;
	}

	uint8_t *grown = rr_realloc(RR_MEM_TXLOG, buf->data, need);

	if (grown == NULL) {
		return RR_ERR_NOMEM;
	}

	buf->data = grown;
	buf->cap = need;
	return RR_OK;
}

/* The block header of entry index, not verified: the tag or CRC check comes with the body. */
static rr_status_t read_header(rr_txlog_t *log, uint64_t index, size_t *fi, uint64_t *off,
                               uint8_t raw[RR_BLOCK_HEADER_BYTES], rr_block_header_t *h)
{
	if (log->broken) {
		return RR_ERR_IO;
	}

	if (index < log->first_index || index > log->last_index) {
		return RR_ERR_NOT_FOUND;
	}

	*fi = find_file(log, index);

	rr_status_t st = rr_txlog_file_locate(log, *fi, index, off);
	size_t n = 0;

	if (st == RR_OK) {
		st = rr_file_pread(&log->files[*fi].file, raw, RR_BLOCK_HEADER_BYTES, *off, &n);
	}

	if (st != RR_OK) {
		return st;
	}

	if (n < RR_BLOCK_HEADER_BYTES || rr_block_header_decode(raw, h) != RR_OK ||
	    h->base_offset != index) {
		return RR_ERR_CORRUPT;
	}

	return RR_OK;
}

rr_status_t rr_txlog_payload_at_least(rr_txlog_t *log, uint64_t index, uint64_t *bytes)
{
	size_t fi = 0;
	uint64_t off = 0;
	uint8_t raw[RR_BLOCK_HEADER_BYTES];
	rr_block_header_t h;
	rr_status_t st = read_header(log, index, &fi, &off, raw, &h);

	if (st != RR_OK) {
		return st;
	}

	uint64_t overhead = RR_TXLOG_ENTRY_FIXED_BYTES + RR_BLOCK_CRC_BYTES;

	*bytes = h.stored_len > overhead ? h.stored_len - overhead : 0;

	return RR_OK;
}

rr_status_t rr_txlog_read(rr_txlog_t *log, uint64_t index, rr_txlog_buf_t *buf,
                          rr_txlog_entry_t *out)
{
	size_t fi = 0;
	uint64_t off = 0;
	uint8_t raw[RR_BLOCK_HEADER_BYTES];
	rr_block_header_t h;
	rr_status_t st = read_header(log, index, &fi, &off, raw, &h);

	if (st != RR_OK) {
		return st;
	}

	txlog_file_t *f = &log->files[fi];
	size_t n = 0;
	size_t tail = rr_block_tail_len(&h, f->aead != NULL);
	size_t rec_len;

	st = rr_txlog_check_block_len(&h);

	if (st == RR_OK) {
		st = ensure_buf(buf, tail);
	}

	if (st == RR_OK) {
		st = rr_file_pread(&f->file, buf->data, tail, off + RR_BLOCK_HEADER_BYTES, &n);
	}

	if (st == RR_OK && n < tail) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		st = rr_block_open(&h, raw, f->aead, buf->data, &rec_len);
	}

	if (st == RR_OK && rr_txlog_entry_decode(buf->data, rec_len, out) != RR_OK) {
		st = RR_ERR_CORRUPT;
	}

	if (st != RR_OK) {
		return st;
	}

	out->index = index;
	out->term = h.base_seq;
	log->cur_valid = index + 1 < f->first_index + f->count;
	log->cur_file = fi;
	log->cur_index = index + 1;
	log->cur_off = off + RR_BLOCK_HEADER_BYTES + tail;
	return RR_OK;
}
