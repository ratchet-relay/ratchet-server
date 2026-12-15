/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/mem.h"
#include "storage_txlog_internal.h"

static rr_status_t ensure_wbuf(rr_txlog_t *log, size_t need)
{
	if (log->wbuf_cap >= need) {
		return RR_OK;
	}

	size_t cap = log->wbuf_cap == 0 ? TXLOG_WRITE_FIRST_BYTES : log->wbuf_cap;

	while (cap < need) {
		cap *= 2;
	}

	uint8_t *grown = rr_realloc(RR_MEM_TXLOG, log->wbuf, cap);

	if (grown == NULL) {
		return RR_ERR_NOMEM;
	}

	log->wbuf = grown;
	log->wbuf_cap = cap;
	return RR_OK;
}

static rr_status_t flush(rr_txlog_t *log, txlog_file_t *f, size_t used)
{
	if (used == 0) {
		return RR_OK;
	}

	rr_status_t st = rr_file_pwrite(&f->file, log->wbuf, used, f->size);

	if (st == RR_OK) {
		f->size += used;
		f->dirty = true;
	}

	return st;
}

static rr_status_t ensure_active(rr_txlog_t *log)
{
	if (log->nfiles == 0) {
		return rr_txlog_file_create(log, log->last_index + 1, 0);
	}

	return RR_OK;
}

/* Make the next file first, so a full disk leaves the old file whole. Then give back its tail. */
static rr_status_t roll(rr_txlog_t *log)
{
	rr_status_t st = rr_txlog_file_create(log, log->last_index + 1, 0);

	if (st != RR_OK) {
		return st;
	}

	txlog_file_t *old = &log->files[log->nfiles - 2];

	old->dirty = true;
	return rr_file_truncate(&old->file, old->size);
}

static rr_status_t validate(const rr_txlog_t *log, const rr_txlog_entry_t *entries, size_t count)
{
	uint64_t term = log->last_term;

	for (size_t i = 0; i < count; i++) {
		const rr_txlog_entry_t *e = &entries[i];

		if (e->kind < RR_TXLOG_NOOP || e->kind > RR_TXLOG_FOUNDING_LIST ||
		    e->payload_len > RR_TXLOG_ENTRY_MAX_BYTES ||
		    (e->payload == NULL && e->payload_len > 0) || e->term == 0 || e->term < term) {
			return RR_ERR_INVALID;
		}

		term = e->term;
	}

	return RR_OK;
}

static rr_status_t seal_entry(rr_txlog_t *log, txlog_file_t *f, const rr_txlog_entry_t *e,
                              size_t used, size_t *total)
{
	size_t body_len = rr_txlog_entry_body_len(e);
	uint8_t *blk = log->wbuf + used;
	rr_block_header_t h;

	memset(&h, 0, sizeof(h));
	h.record_count = 1;
	h.base_offset = log->last_index + 1;
	h.base_seq = e->term;
	rr_txlog_entry_t stamped = *e;

	stamped.group_id = log->group_id;
	rr_txlog_entry_encode(&stamped, blk + RR_BLOCK_HEADER_BYTES);

	rr_status_t st = rr_block_seal(&h, f->aead, blk, body_len, total);

	if (st == RR_OK) {
		st = rr_txlog_file_note(f, f->size + used);
	}

	if (st == RR_OK) {
		log->last_index++;
		log->last_term = e->term;
	}

	return st;
}

static rr_status_t append_all(rr_txlog_t *log, const rr_txlog_entry_t *entries, size_t count)
{
	size_t used = 0;
	rr_status_t st = RR_OK;

	for (size_t i = 0; st == RR_OK && i < count; i++) {
		txlog_file_t *f = &log->files[log->nfiles - 1];
		size_t need = RR_BLOCK_HEADER_BYTES + rr_txlog_entry_body_len(&entries[i]) +
		              RR_BLOCK_CRC_BYTES + RR_AEAD_TAG_BYTES;

		if (f->count > 0 && f->size + used + need > log->file_bytes) {
			st = flush(log, f, used);
			used = 0;

			if (st == RR_OK) {
				st = roll(log);
			}

			f = &log->files[log->nfiles - 1];
		}

		if (st == RR_OK && used > 0 && used + need > TXLOG_WRITE_BATCH_BYTES) {
			st = flush(log, f, used);
			used = 0;
		}

		if (st == RR_OK) {
			st = ensure_wbuf(log, used + need);
		}

		size_t total = 0;

		if (st == RR_OK) {
			st = seal_entry(log, f, &entries[i], used, &total);
		}

		used += total;
	}

	return st == RR_OK ? flush(log, &log->files[log->nfiles - 1], used) : st;
}

rr_status_t rr_txlog_append(rr_txlog_t *log, const rr_txlog_entry_t *entries, size_t count,
                            uint64_t *first_index)
{
	if (log->broken) {
		return RR_ERR_IO;
	}

	if (entries == NULL || count == 0 || first_index == NULL) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = validate(log, entries, count);

	if (st != RR_OK) {
		return st;
	}

	uint64_t start = log->last_index + 1;
	size_t nfiles = log->nfiles;

	st = ensure_active(log);

	if (st == RR_OK) {
		st = append_all(log, entries, count);
	}

	/* A new file that found the disk full is gone again and nothing else changed. */
	bool unchanged = log->last_index + 1 == start && log->nfiles == nfiles;

	if (st == RR_ERR_NOSPACE && unchanged) {
		return st;
	}

	if (st != RR_OK) {
		log->broken = true;
		return st;
	}

	if (log->wbuf_cap > TXLOG_WRITE_KEEP_BYTES) {
		rr_free(log->wbuf);
		log->wbuf = NULL;
		log->wbuf_cap = 0;
	}

	*first_index = start;
	return RR_OK;
}
