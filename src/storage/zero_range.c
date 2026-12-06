/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "storage_scan_internal.h"

#define ZERO_CHUNK (64u * 1024u)

static bool is_zero(const uint8_t *p, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (p[i] != 0) {
			return false;
		}
	}

	return true;
}

static rr_status_t walk(const rr_file_t *file, uint64_t from, uint64_t to, rr_mem_tag_t tag,
                        bool fix, bool *zero)
{
	uint8_t *buf = rr_alloc(tag, ZERO_CHUNK);
	rr_status_t st = RR_OK;
	bool all = true;
	uint64_t pos = from;

	if (buf == NULL) {
		return RR_ERR_NOMEM;
	}

	while (st == RR_OK && pos < to) {
		uint64_t left = to - pos;
		size_t want = left < ZERO_CHUNK ? (size_t) left : ZERO_CHUNK;
		size_t n = 0;

		st = rr_file_pread(file, buf, want, pos, &n);

		if (st != RR_OK || n == 0) {
			break;
		}

		if (!is_zero(buf, n)) {
			all = false;

			if (!fix) {
				break;
			}

			memset(buf, 0, n);
			st = rr_file_pwrite(file, buf, n, pos);
		}

		pos += n;
	}

	rr_free(buf);
	*zero = all;
	return st;
}

rr_status_t rr_storage_range_zero(const rr_file_t *file, uint64_t from, uint64_t to,
                                  rr_mem_tag_t tag, bool *zero)
{
	return walk(file, from, to, tag, false, zero);
}

rr_status_t rr_storage_zero_fill(const rr_file_t *file, uint64_t from, uint64_t to,
                                 rr_mem_tag_t tag)
{
	bool zero;

	return walk(file, from, to, tag, true, &zero);
}
