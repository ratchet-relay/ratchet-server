/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ratchet/core/mem.h"
#include "ratchet/format/block.h"
#include "ratchet/format/file_header.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/segment_files.h"

#define PART_DIGITS 5u
#define OFFSET_DIGITS 20u

typedef struct list_ctx {
	uint64_t *bases;
	size_t count;
	size_t cap;
} list_ctx_t;

rr_status_t rr_segment_part_dir(const char *dir, uint32_t part, char *out, size_t cap)
{
	int n = snprintf(out, cap, "%s/%05u", dir, (unsigned) part);

	return n > 0 && (size_t) n < cap ? RR_OK : RR_ERR_INVALID;
}

rr_status_t rr_segment_file_name(uint64_t base_offset, char *out, size_t cap)
{
	int n = snprintf(out, cap, "%020llu.prt", (unsigned long long) base_offset);

	return n > 0 && (size_t) n < cap ? RR_OK : RR_ERR_INVALID;
}

rr_status_t rr_segment_file_path(const char *dir, uint32_t part, uint64_t base_offset, char *out,
                                 size_t cap)
{
	int n = snprintf(out, cap, "%s/%05u/%020llu.prt", dir, (unsigned) part,
	                 (unsigned long long) base_offset);

	return n > 0 && (size_t) n < cap ? RR_OK : RR_ERR_INVALID;
}

static bool digits(const char *s, size_t n, uint64_t *value)
{
	uint64_t v = 0;

	for (size_t i = 0; i < n; i++) {
		if (s[i] < '0' || s[i] > '9') {
			return false;
		}

		uint64_t d = (uint64_t) (s[i] - '0');

		if (v > (UINT64_MAX - d) / 10u) {
			return false;
		}

		v = v * 10u + d;
	}

	*value = v;
	return true;
}

/* Strict: the name must be exactly what rr_segment_file_name makes. */
static bool parse_name(const char *name, uint64_t *base)
{
	const size_t len = OFFSET_DIGITS + 4u;

	return strlen(name) == len && strcmp(name + OFFSET_DIGITS, ".prt") == 0 &&
	       digits(name, OFFSET_DIGITS, base);
}

bool rr_segment_file_parse(const char *name, uint64_t *base_offset)
{
	return name != NULL && parse_name(name, base_offset);
}

bool rr_segment_part_parse(const char *name, uint32_t *part)
{
	uint64_t p = 0;

	if (name == NULL || strlen(name) != PART_DIGITS || !digits(name, PART_DIGITS, &p)) {
		return false;
	}

	*part = (uint32_t) p;
	return true;
}

rr_status_t rr_segment_peek_topic_id(const char *path, uint32_t *topic_id)
{
	rr_path_kind_t kind = RR_PATH_OTHER;
	rr_file_t f;
	uint8_t raw[RR_FILE_HEADER_BYTES];
	rr_file_header_t h;
	size_t n = 0;
	rr_status_t st = rr_path_kind(path, &kind);

	if (st != RR_OK) {
		return st;
	}

	if (kind != RR_PATH_FILE) {
		return RR_ERR_INVALID;
	}

	st = rr_file_open(path, RR_FILE_READ, &f);

	if (st != RR_OK) {
		return st;
	}

	st = rr_file_pread(&f, raw, sizeof(raw), 0, &n);
	rr_file_close(&f);

	if (st != RR_OK) {
		return st;
	}

	if (n != sizeof(raw)) {
		return RR_ERR_CORRUPT;
	}

	st = rr_file_header_decode(raw, &h);

	if (st == RR_OK && h.type != RR_FILE_TYPE_SEGMENT && h.type != RR_FILE_TYPE_IDINDEX &&
	    h.type != RR_FILE_TYPE_SEQINDEX) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		*topic_id = h.topic_id;
	}

	return st;
}

static rr_status_t visit(const char *name, void *ctx)
{
	list_ctx_t *c = ctx;
	uint64_t base = 0;

	if (!parse_name(name, &base)) {
		return RR_OK;
	}

	if (c->count == c->cap) {
		size_t cap = c->cap == 0 ? 8 : c->cap * 2;
		uint64_t *grown = rr_realloc(RR_MEM_SEGMENT, c->bases, cap * sizeof(*grown));

		if (grown == NULL) {
			return RR_ERR_NOMEM;
		}

		c->bases = grown;
		c->cap = cap;
	}

	c->bases[c->count++] = base;
	return RR_OK;
}

static int base_cmp(const void *pa, const void *pb)
{
	uint64_t a = *(const uint64_t *) pa;
	uint64_t b = *(const uint64_t *) pb;

	return a < b ? -1 : (a > b ? 1 : 0);
}

rr_status_t rr_segment_list(const char *dir, uint32_t part, uint64_t **bases, size_t *count)
{
	if (dir == NULL || bases == NULL || count == NULL) {
		return RR_ERR_INVALID;
	}

	char pdir[RR_SEGMENT_DIR_BYTES];
	list_ctx_t c = {0};
	rr_status_t st = rr_segment_part_dir(dir, part, pdir, sizeof(pdir));

	if (st == RR_OK) {
		st = rr_dir_list(pdir, visit, &c);
	}

	if (st == RR_ERR_NOT_FOUND) {
		st = RR_OK;
	}

	if (st != RR_OK) {
		rr_free(c.bases);
		return st;
	}

	if (c.count > 1) {
		qsort(c.bases, c.count, sizeof(*c.bases), base_cmp);
	}

	*bases = c.bases;
	*count = c.count;
	return RR_OK;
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

rr_status_t rr_segment_drop_torn(const char *path, uint64_t base, uint64_t synced_next,
                                 bool *dropped)
{
	if (path == NULL || dropped == NULL) {
		return RR_ERR_INVALID;
	}

	rr_file_t f;
	uint8_t raw[RR_FILE_HEADER_BYTES];
	uint64_t size = 0;
	size_t n = 0;

	*dropped = false;
	f.fd = -1;

	rr_status_t st = rr_file_open(path, RR_FILE_READ, &f);

	if (st == RR_OK) {
		st = rr_file_size(&f, &size);
	}

	if (st == RR_OK && size <= sizeof(raw)) {
		st = rr_file_pread(&f, raw, sizeof(raw), 0, &n);
	}

	rr_file_close(&f);

	if (st != RR_OK || size > sizeof(raw) || (n == sizeof(raw) && !all_zero(raw, n))) {
		return st;
	}

	if (base < synced_next) {
		return RR_ERR_CORRUPT;
	}

	st = rr_file_unlink(path);
	*dropped = st == RR_OK;
	return st;
}

rr_status_t rr_segment_first_block(const char *path, uint64_t *base_seq, uint64_t *base_ts_us,
                                   bool *has)
{
	if (path == NULL || base_seq == NULL || base_ts_us == NULL || has == NULL) {
		return RR_ERR_INVALID;
	}

	rr_file_t f;
	uint8_t raw[RR_BLOCK_HEADER_BYTES];
	rr_block_header_t h;
	uint64_t size = 0;
	size_t n = 0;

	*has = false;
	f.fd = -1;

	rr_status_t st = rr_file_open(path, RR_FILE_READ, &f);

	if (st == RR_OK) {
		st = rr_file_size(&f, &size);
	}

	if (st == RR_OK && size >= RR_FILE_HEADER_BYTES + RR_BLOCK_HEADER_BYTES) {
		st = rr_file_pread(&f, raw, sizeof(raw), RR_FILE_HEADER_BYTES, &n);

		if (st == RR_OK && (n != sizeof(raw) || rr_block_header_decode(raw, &h) != RR_OK)) {
			st = RR_ERR_CORRUPT;
		}

		if (st == RR_OK) {
			*base_seq = h.base_seq;
			*base_ts_us = h.base_ts_us;
			*has = true;
		}
	}

	rr_file_close(&f);
	return st;
}

rr_status_t rr_segment_find(const char *dir, uint32_t part, uint64_t seq, uint64_t *base)
{
	if (dir == NULL || base == NULL) {
		return RR_ERR_INVALID;
	}

	uint64_t *bases = NULL;
	size_t count = 0;
	rr_status_t st = rr_segment_list(dir, part, &bases, &count);

	if (st == RR_OK && count == 0) {
		st = RR_ERR_NOT_FOUND;
	}

	/* The files before lo start at or below seq, the files from hi on start above it or are empty.
	 */
	size_t lo = 0;
	size_t hi = count;

	while (st == RR_OK && lo + 1 < hi) {
		size_t mid = lo + (hi - lo) / 2u;
		char path[RR_SEGMENT_DIR_BYTES + RR_SEGMENT_NAME_BYTES];
		uint64_t first = 0;
		uint64_t ts = 0;
		bool has = false;

		st = rr_segment_file_path(dir, part, bases[mid], path, sizeof(path));

		if (st == RR_OK) {
			st = rr_segment_first_block(path, &first, &ts, &has);
		}

		if (st != RR_OK) {
			break;
		}

		if (has && first <= seq) {
			lo = mid;
		} else {
			hi = mid;
		}
	}

	if (st == RR_OK) {
		*base = bases[lo];
	}

	rr_free(bases);
	return st;
}

static rr_status_t file_size_of(const char *path, uint64_t *size)
{
	rr_file_t f;

	f.fd = -1;

	rr_status_t st = rr_file_open(path, RR_FILE_READ, &f);

	if (st == RR_OK) {
		st = rr_file_size(&f, size);
	}

	rr_file_close(&f);
	return st;
}

/* Open the index of a file. Any failure but a lack of memory means: no usable index. */
static rr_status_t load_index(const char *dir, uint32_t part, uint64_t base, uint64_t seg_size,
                              rr_seqindex_t **ix)
{
	char path[RR_SEGMENT_DIR_BYTES + RR_SEGMENT_NAME_BYTES];
	rr_status_t st = rr_seqindex_path(dir, part, base, path, sizeof(path));

	*ix = NULL;

	if (st == RR_OK) {
		st = rr_seqindex_open(path, part, base, seg_size, ix);
	}

	return st == RR_ERR_NOMEM ? st : RR_OK;
}

rr_status_t rr_segment_seek_entry(const char *dir, uint32_t part, uint64_t base, uint64_t seg_size,
                                  uint64_t seq, rr_seqindex_entry_t *entry, bool *found)
{
	rr_seqindex_t *ix = NULL;
	rr_status_t st = load_index(dir, part, base, seg_size, &ix);

	*found = st == RR_OK && ix != NULL && rr_seqindex_find_seq(ix, seq, entry);
	rr_seqindex_close(ix);
	return st;
}

rr_status_t rr_segment_time_hint(const char *dir, uint32_t part, uint64_t ts_us, uint64_t *seq,
                                 bool *has)
{
	if (dir == NULL || seq == NULL || has == NULL) {
		return RR_ERR_INVALID;
	}

	uint64_t *bases = NULL;
	size_t count = 0;
	rr_status_t st = rr_segment_list(dir, part, &bases, &count);

	*has = false;

	/* The files before lo start below ts_us, the files from hi on start at or above it or are
	 * empty. */
	size_t lo = 0;
	size_t hi = count;

	while (st == RR_OK && lo + 1 < hi) {
		size_t mid = lo + (hi - lo) / 2u;
		char path[RR_SEGMENT_DIR_BYTES + RR_SEGMENT_NAME_BYTES];
		uint64_t first = 0;
		uint64_t ts = 0;
		bool got = false;

		st = rr_segment_file_path(dir, part, bases[mid], path, sizeof(path));

		if (st == RR_OK) {
			st = rr_segment_first_block(path, &first, &ts, &got);
		}

		if (st != RR_OK) {
			break;
		}

		if (got && ts < ts_us) {
			lo = mid;
		} else {
			hi = mid;
		}
	}

	if (st == RR_OK && count > 0) {
		char path[RR_SEGMENT_DIR_BYTES + RR_SEGMENT_NAME_BYTES];
		uint64_t ts = 0;

		st = rr_segment_file_path(dir, part, bases[lo], path, sizeof(path));

		if (st == RR_OK) {
			st = rr_segment_first_block(path, seq, &ts, has);
		}

		if (st == RR_OK && *has && ts < ts_us) {
			uint64_t size = 0;
			rr_seqindex_t *ix = NULL;
			rr_seqindex_entry_t e;

			st = file_size_of(path, &size);

			if (st == RR_OK) {
				st = load_index(dir, part, bases[lo], size, &ix);
			}

			if (st == RR_OK && ix != NULL && rr_seqindex_find_time(ix, ts_us, &e)) {
				*seq = e.base_seq;
			}

			rr_seqindex_close(ix);
		}
	}

	rr_free(bases);
	return st;
}

rr_status_t rr_segment_seal_indexes(const char *dir, uint32_t part, uint32_t *built)
{
	if (dir == NULL || built == NULL) {
		return RR_ERR_INVALID;
	}

	uint64_t *bases = NULL;
	size_t count = 0;
	rr_status_t result = rr_segment_list(dir, part, &bases, &count);

	*built = 0;

	for (size_t i = 0; result == RR_OK && i + 1 < count; i++) {
		char seg[RR_SEGMENT_DIR_BYTES + RR_SEGMENT_NAME_BYTES];
		char idx[RR_SEGMENT_DIR_BYTES + RR_SEGMENT_NAME_BYTES];
		rr_seqindex_t *ix = NULL;
		uint64_t size = 0;
		rr_status_t st = rr_segment_file_path(dir, part, bases[i], seg, sizeof(seg));

		if (st == RR_OK) {
			st = rr_seqindex_path(dir, part, bases[i], idx, sizeof(idx));
		}

		if (st == RR_OK) {
			st = file_size_of(seg, &size);
		}

		if (st == RR_OK) {
			st = load_index(dir, part, bases[i], size, &ix);
		}

		if (st == RR_OK && ix == NULL) {
			st = rr_seqindex_build(seg, idx);
			*built += st == RR_OK ? 1u : 0u;
		}

		rr_seqindex_close(ix);
		result = st == RR_ERR_NOT_FOUND ? RR_OK : st;
	}

	rr_free(bases);
	return result;
}
