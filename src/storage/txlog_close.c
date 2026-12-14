/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/mem.h"
#include "storage_txlog_internal.h"

void rr_txlog_close(rr_txlog_t *log)
{
	if (log == NULL) {
		return;
	}

	for (size_t i = 0; i < log->nfiles; i++) {
		rr_txlog_file_free(&log->files[i]);
	}

	rr_file_close(&log->mark_file);

	rr_crypto_cleanse(log->kek, sizeof(log->kek));
	rr_free(log->files);
	rr_free(log->wbuf);
	rr_free(log);
}

void rr_txlog_buf_free(rr_txlog_buf_t *buf)
{
	rr_free(buf->data);
	buf->data = NULL;
	buf->cap = 0;
}

uint64_t rr_txlog_first_index(const rr_txlog_t *log)
{
	return log->first_index;
}

uint64_t rr_txlog_last_index(const rr_txlog_t *log)
{
	return log->last_index;
}

uint64_t rr_txlog_last_term(const rr_txlog_t *log)
{
	return log->last_term;
}

uint64_t rr_txlog_base_term(const rr_txlog_t *log)
{
	return log->nfiles == 0 ? 0 : log->files[0].hdr.base_term;
}

uint64_t rr_txlog_synced_index(const rr_txlog_t *log)
{
	return log->synced_index;
}

uint64_t rr_txlog_active_bytes(const rr_txlog_t *log)
{
	return log->nfiles == 0 ? 0 : log->files[log->nfiles - 1].size;
}

uint64_t rr_txlog_reserved_bytes(const rr_txlog_t *log)
{
	return (uint64_t) atomic_load_explicit(&log->shown_files, memory_order_acquire) *
	       log->file_bytes;
}

size_t rr_txlog_file_count(const rr_txlog_t *log)
{
	return log->nfiles;
}
