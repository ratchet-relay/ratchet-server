/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/mem.h"
#include "storage_txlog_internal.h"

#define NAME_PREFIX "log-"
#define NAME_SUFFIX ".bin"
#define NAME_DIGITS 20u

#ifdef RR_TEST_HOOKS
#include "ratchet/storage/storage_test.h"

void rr_storage_test_txlog_full(rr_txlog_t *log, bool full)
{
	atomic_store(&log->test_full, full);
}
#endif

rr_status_t rr_txlog_file_path(const char *dir, uint64_t first_index, char *out, size_t cap)
{
	int n = snprintf(out, cap, "%s/log-%020llu.bin", dir, (unsigned long long) first_index);

	return n > 0 && (size_t) n < cap ? RR_OK : RR_ERR_INVALID;
}

bool rr_txlog_name_parse(const char *name, uint64_t *first)
{
	size_t prefix = strlen(NAME_PREFIX);

	if (strlen(name) != prefix + NAME_DIGITS + strlen(NAME_SUFFIX) ||
	    strncmp(name, NAME_PREFIX, prefix) != 0 ||
	    strcmp(name + prefix + NAME_DIGITS, NAME_SUFFIX) != 0) {
		return false;
	}

	uint64_t v = 0;

	for (size_t i = 0; i < NAME_DIGITS; i++) {
		char c = name[prefix + i];

		if (c < '0' || c > '9' || v > (UINT64_MAX - (uint64_t) (c - '0')) / 10u) {
			return false;
		}

		v = v * 10u + (uint64_t) (c - '0');
	}

	*first = v;
	return v >= 1;
}

rr_status_t rr_txlog_check_block_len(const rr_block_header_t *h)
{
	return h->stored_len <=
	               RR_TXLOG_ENTRY_FIXED_BYTES + RR_TXLOG_ENTRY_MAX_BYTES + RR_BLOCK_CRC_BYTES
	           ? RR_OK
			   : RR_ERR_CORRUPT;
}

void rr_txlog_file_free(txlog_file_t *f)
{
	rr_file_close(&f->file);
	rr_aead_destroy(f->aead);
	rr_free(f->offsets);
	f->aead = NULL;
	f->offsets = NULL;
}

static rr_status_t push_offset(txlog_file_t *f, uint64_t off)
{
	if (f->offsets_len == f->offsets_cap) {
		size_t cap = f->offsets_cap == 0 ? 64 : f->offsets_cap * 2;
		uint64_t *grown = rr_realloc(RR_MEM_TXLOG, f->offsets, cap * sizeof(uint64_t));

		if (grown == NULL) {
			return RR_ERR_NOMEM;
		}

		f->offsets = grown;
		f->offsets_cap = cap;
	}

	f->offsets[f->offsets_len++] = off;
	return RR_OK;
}

rr_status_t rr_txlog_file_note(txlog_file_t *f, uint64_t off)
{
	if (f->count % TXLOG_INDEX_STRIDE == 0) {
		rr_status_t st = push_offset(f, off);

		if (st != RR_OK) {
			return st;
		}
	}

	f->count++;
	return RR_OK;
}

static rr_status_t push_file(rr_txlog_t *log, const txlog_file_t *f)
{
	if (log->nfiles == log->files_cap) {
		size_t cap = log->files_cap == 0 ? 8 : log->files_cap * 2;
		txlog_file_t *grown = rr_realloc(RR_MEM_TXLOG, log->files, cap * sizeof(txlog_file_t));

		if (grown == NULL) {
			return RR_ERR_NOMEM;
		}

		log->files = grown;
		log->files_cap = cap;
	}

	log->files[log->nfiles++] = *f;
	atomic_store_explicit(&log->shown_files, log->nfiles, memory_order_release);
	return RR_OK;
}

rr_status_t rr_txlog_file_create(rr_txlog_t *log, uint64_t first_index, uint64_t base_term)
{
	txlog_file_t f;
	char path[TXLOG_PATH_MAX];
	uint8_t dek[RR_KEY_BYTES] = {0};
	uint8_t raw[RR_FILE_HEADER_BYTES];
	bool created = false;

	memset(&f, 0, sizeof(f));
	f.file.fd = -1;
	f.first_index = first_index;
	f.hdr.type = RR_FILE_TYPE_TXLOG;
	f.hdr.group_id = log->group_id;
	f.hdr.base_offset = first_index;
	f.hdr.base_term = base_term;

	rr_status_t st = rr_txlog_file_path(log->dir, first_index, path, sizeof(path));

	if (st == RR_OK && log->encrypted) {
		f.hdr.flags = RR_FILE_FLAG_ENCRYPTED;
		st = rr_crypto_random(dek, sizeof(dek));

		if (st == RR_OK) {
			st = rr_crypto_wrap_key(log->kek, dek, f.hdr.wrapped_dek);
		}

		if (st == RR_OK) {
			st = rr_aead_create(dek, &f.aead);
		}
	}

	if (st == RR_OK) {
		st = rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL,
		                  &f.file);
		created = st == RR_OK;
	}

	/* Reserve first: a full disk then fails as RR_ERR_NOSPACE, not as a failed write. */
	if (st == RR_OK) {
		st = rr_file_prealloc(&f.file, log->file_bytes);
	}

#ifdef RR_TEST_HOOKS
	if (st == RR_OK && atomic_load(&log->test_full)) {
		st = RR_ERR_NOSPACE;
	}
#endif

	if (st == RR_OK) {
		rr_file_header_encode(&f.hdr, raw);
		st = rr_file_pwrite(&f.file, raw, sizeof(raw), 0);
	}

	if (st == RR_OK) {
		f.size = RR_FILE_HEADER_BYTES;
		f.dirty = true;
		st = push_file(log, &f);
	}

	rr_crypto_cleanse(dek, sizeof(dek));

	if (st != RR_OK) {
		rr_txlog_file_free(&f);

		if (created) {
			rr_status_t ust = rr_file_unlink(path);

			(void) ust;
		}

		return st;
	}

	log->dir_dirty = true;
	return RR_OK;
}

static int all_zero(const uint8_t *p, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (p[i] != 0) {
			return 0;
		}
	}

	return 1;
}

rr_status_t rr_txlog_check_entry(rr_block_scan_t *s, const rr_block_header_t *h,
                                 const uint8_t *records, size_t len)
{
	rr_txlog_entry_t e;

	if (h->record_count != 1 || rr_txlog_entry_decode(records, len, &e) != RR_OK ||
	    e.group_id != s->hdr->group_id || h->base_seq == 0) {
		return RR_ERR_CORRUPT;
	}

	if (s->has_last && h->base_seq < s->last_seq) {
		return RR_ERR_CORRUPT;
	}

	s->last_seq = h->base_seq;
	s->has_last = true;
	return RR_OK;
}

/* *damaged is true when a block after the first passes the end of a file of the reserved size. */
static rr_status_t length_damaged(const txlog_file_t *f, const rr_block_scan_t *scan,
                                  uint64_t file_bytes, bool *damaged)
{
	bool zero = true;
	rr_status_t st = RR_OK;

	/* Append never lets such a block pass file_bytes, so a write cannot have torn it there. */
	if (scan->past_end && f->count > 0 && scan->file_size >= file_bytes) {
		st = rr_storage_range_zero(&f->file, scan->pos + RR_BLOCK_HEADER_BYTES, scan->file_size,
		                           RR_MEM_TXLOG, &zero);
	}

	*damaged = !zero;
	return st;
}

static rr_status_t scan_file(txlog_file_t *f, bool is_last, uint64_t synced_through,
                             uint64_t file_bytes, uint64_t *term, bool *has_term, rr_aead_t *aead)
{
	rr_block_scan_t scan;
	rr_scan_result_t res = RR_SCAN_END;
	rr_block_header_t h;
	const uint8_t *rec;
	size_t rec_len;
	rr_status_t st =
	    rr_block_scan_init(&scan, &f->file, &f->hdr, aead, rr_txlog_check_entry, RR_MEM_TXLOG);

	if (st != RR_OK) {
		return st;
	}

	/* The first file of a log that a snapshot started has no entry before it: its head has the
	 * term. */
	if (!*has_term && f->hdr.base_term != 0) {
		*term = f->hdr.base_term;
		*has_term = true;
	}

	scan.zero_tail = true;
	scan.last_seq = *term;
	scan.has_last = *has_term;

	for (;;) {
		uint64_t off = scan.pos;

		st = rr_block_scan_next(&scan, &res, &h, &rec, &rec_len);

		if (st != RR_OK || res != RR_SCAN_BLOCK) {
			break;
		}

		st = rr_txlog_file_note(f, off);

		if (st != RR_OK) {
			break;
		}
	}

	if (st == RR_OK && res == RR_SCAN_TORN && !is_last) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK && is_last) {
		bool damaged;

		st = length_damaged(f, &scan, file_bytes, &damaged);

		if (st == RR_OK && damaged) {
			st = RR_ERR_CORRUPT;
		}
	}

	/* The tail of the last file is cut off below, so it must hold no entry that was synced. */
	if (st == RR_OK && is_last && scan.pos < scan.file_size && scan.next_offset <= synced_through) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK && scan.pos < scan.file_size && is_last) {
		st = rr_storage_zero_fill(&f->file, scan.pos, scan.file_size, RR_MEM_TXLOG);
	}

	if (st == RR_OK && scan.pos < scan.file_size && !is_last) {
		bool zero;

		st = rr_storage_range_zero(&f->file, scan.pos, scan.file_size, RR_MEM_TXLOG, &zero);

		if (st == RR_OK) {
			st = zero ? rr_file_truncate(&f->file, scan.pos) : RR_ERR_CORRUPT;
		}
	}

	f->size = scan.pos;
	*term = scan.last_seq;
	*has_term = scan.has_last;
	rr_block_scan_free(&scan);
	return st;
}

rr_status_t rr_txlog_file_load(rr_txlog_t *log, uint64_t first_index, bool is_last, uint64_t *term,
                               bool *has_term, bool *dropped)
{
	txlog_file_t f;
	char path[TXLOG_PATH_MAX];
	uint8_t raw[RR_FILE_HEADER_BYTES];
	size_t n = 0;

	*dropped = false;
	memset(&f, 0, sizeof(f));
	f.file.fd = -1;
	f.first_index = first_index;

	rr_status_t st = rr_txlog_file_path(log->dir, first_index, path, sizeof(path));

	if (st == RR_OK) {
		st = rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE, &f.file);
	}

	if (st == RR_OK) {
		st = rr_file_pread(&f.file, raw, sizeof(raw), 0, &n);
	}

	bool torn_head = st == RR_OK && (n < sizeof(raw) || all_zero(raw, sizeof(raw)));

	if (torn_head && is_last && first_index <= log->synced_through) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK && torn_head && is_last) {
		/* A crash while the file was made. It holds no entry. */
		rr_file_close(&f.file);
		*dropped = true;
		return rr_file_unlink(path);
	}

	if (st == RR_OK) {
		st = rr_block_load_header(&f.file, log->encrypted ? log->kek : NULL, &f.hdr, &f.aead);
	}

	if (st == RR_OK && (f.hdr.type != RR_FILE_TYPE_TXLOG || f.hdr.group_id != log->group_id ||
	                    f.hdr.base_offset != first_index)) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		st = scan_file(&f, is_last, log->synced_through, log->file_bytes, term, has_term, f.aead);
	}

	if (st == RR_OK) {
		f.dirty = true;
		st = push_file(log, &f);
	}

	if (st != RR_OK) {
		rr_txlog_file_free(&f);
	}

	return st;
}

rr_status_t rr_txlog_file_locate(rr_txlog_t *log, size_t file_idx, uint64_t index,
                                 uint64_t *off_out)
{
	txlog_file_t *f = &log->files[file_idx];

	if (index < f->first_index || index - f->first_index >= f->count) {
		return RR_ERR_NOT_FOUND;
	}

	uint64_t k = index - f->first_index;
	size_t slot = (size_t) (k / TXLOG_INDEX_STRIDE);
	uint64_t at = f->first_index + (uint64_t) slot * TXLOG_INDEX_STRIDE;
	uint64_t off = f->offsets[slot];

	if (log->cur_valid && log->cur_file == file_idx && log->cur_index >= at &&
	    log->cur_index <= index) {
		at = log->cur_index;
		off = log->cur_off;
	}

	while (at < index) {
		uint8_t raw[RR_BLOCK_HEADER_BYTES];
		rr_block_header_t h;
		size_t n = 0;
		rr_status_t st = rr_file_pread(&f->file, raw, sizeof(raw), off, &n);

		if (st != RR_OK) {
			return st;
		}

		if (n < sizeof(raw) || rr_block_header_decode(raw, &h) != RR_OK) {
			return RR_ERR_CORRUPT;
		}

		off += RR_BLOCK_HEADER_BYTES + rr_block_tail_len(&h, f->aead != NULL);
		at++;
	}

	*off_out = off;
	return RR_OK;
}

rr_status_t rr_txlog_file_remove(rr_txlog_t *log, size_t idx)
{
	char path[TXLOG_PATH_MAX];
	rr_status_t st = rr_txlog_file_path(log->dir, log->files[idx].first_index, path, sizeof(path));

	rr_txlog_file_free(&log->files[idx]);
	memmove(&log->files[idx], &log->files[idx + 1], (log->nfiles - idx - 1) * sizeof(txlog_file_t));
	log->nfiles--;
	atomic_store_explicit(&log->shown_files, log->nfiles, memory_order_release);
	log->cur_valid = false;
	log->dir_dirty = true;

	if (st == RR_OK) {
		st = rr_file_unlink(path);
	}

	return st;
}
