/* SPDX-License-Identifier: AGPL-3.0-only */

#include "storage_txlog_internal.h"

/* Cut the active file so it holds only the entries below from. */
static rr_status_t cut_active(rr_txlog_t *log, uint64_t from)
{
	txlog_file_t *f = &log->files[log->nfiles - 1];
	uint64_t keep = from - f->first_index;

	if (keep >= f->count) {
		return RR_OK;
	}

	uint64_t off;
	rr_status_t st = rr_txlog_file_locate(log, log->nfiles - 1, from, &off);

	if (st == RR_OK) {
		st = rr_storage_zero_fill(&f->file, off, f->size, RR_MEM_TXLOG);
	}

	/* An entry that is cut must not come back inside a later torn write: the open reports it. */
	if (st == RR_OK) {
		st = rr_file_sync(&f->file);
	}

	if (st != RR_OK) {
		return st;
	}

	f->size = off;
	f->count = keep;
	f->offsets_len = (size_t) ((keep + TXLOG_INDEX_STRIDE - 1) / TXLOG_INDEX_STRIDE);
	f->dirty = true;
	return RR_OK;
}

rr_status_t rr_txlog_truncate_suffix(rr_txlog_t *log, uint64_t from_index)
{
	if (log->broken) {
		return RR_ERR_IO;
	}

	if (from_index > log->last_index) {
		return RR_OK;
	}

	if (from_index < log->first_index ||
	    (from_index == log->first_index && log->first_index != 1)) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_txlog_mark_lower(log, from_index - 1);

	if (st != RR_OK) {
		return st;
	}

	log->cur_valid = false;

	while (st == RR_OK && log->nfiles > 1 &&
	       log->files[log->nfiles - 1].first_index >= from_index) {
		st = rr_txlog_file_remove(log, log->nfiles - 1);
	}

	if (st == RR_OK) {
		st = cut_active(log, from_index);
	}

	if (st == RR_OK) {
		st = rr_file_prealloc(&log->files[log->nfiles - 1].file, log->file_bytes);
		log->files[log->nfiles - 1].dirty = true;
	}

	if (st != RR_OK) {
		log->broken = true;
		return st;
	}

	log->last_index = from_index - 1;

	if (log->synced_index > log->last_index) {
		log->synced_index = log->last_index;
	}

	if (log->last_index == 0) {
		log->last_term = 0;
		return RR_OK;
	}

	rr_txlog_buf_t buf = {NULL, 0};
	rr_txlog_entry_t e;

	st = rr_txlog_read(log, log->last_index, &buf, &e);

	if (st == RR_OK) {
		log->last_term = e.term;
	} else {
		log->broken = true;
	}

	rr_txlog_buf_free(&buf);
	return st;
}
