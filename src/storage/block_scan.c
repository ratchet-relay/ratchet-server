/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#ifdef RR_TEST_HOOKS
#include <stdatomic.h>

#include "ratchet/storage/storage_test.h"
#endif

#include "storage_scan_internal.h"

rr_status_t rr_block_scan_init(rr_block_scan_t *s, const rr_file_t *file,
                               const rr_file_header_t *hdr, rr_aead_t *aead,
                               rr_scan_validate_fn validate, rr_mem_tag_t tag)
{
	memset(s, 0, sizeof(*s));
	s->file = file;
	s->hdr = hdr;
	s->aead = aead;
	s->validate = validate;
	s->tag = tag;

	rr_status_t st = rr_file_size(file, &s->file_size);

	if (st != RR_OK) {
		return st;
	}

	if (s->file_size < RR_FILE_HEADER_BYTES) {
		return RR_ERR_CORRUPT;
	}

	s->pos = RR_FILE_HEADER_BYTES;
	s->next_offset = hdr->base_offset;
	return RR_OK;
}

void rr_block_scan_free(rr_block_scan_t *s)
{
	rr_free(s->buf);
	s->buf = NULL;
	s->buf_cap = 0;
}

#ifdef RR_TEST_HOOKS
static _Atomic unsigned test_fail_open;

void rr_storage_test_fail_block_open(unsigned nth)
{
	atomic_store(&test_fail_open, nth);
}

static bool test_fail_now(void)
{
	unsigned n = atomic_load(&test_fail_open);

	while (n != 0) {
		if (atomic_compare_exchange_weak(&test_fail_open, &n, n - 1)) {
			return n == 1;
		}
	}

	return false;
}
#endif

static int all_zero(const uint8_t *p, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (p[i] != 0) {
			return 0;
		}
	}

	return 1;
}

/* *found is true when the block at s->pos holds a whole next block that passes its check. */
static rr_status_t block_inside(rr_block_scan_t *s, const rr_block_header_t *h, size_t tail,
                                bool *found)
{
	uint64_t want = s->next_offset + h->record_count;
	bool loaded = false;

	*found = false;

	for (size_t i = 0; i + RR_BLOCK_HEADER_BYTES < tail; i++) {
		rr_block_header_t c;
		size_t n = 0;
		size_t len;

		/* A failed open may have changed the bytes it worked on. */
		if (!loaded) {
			rr_status_t st =
			    rr_file_pread(s->file, s->buf, tail, s->pos + RR_BLOCK_HEADER_BYTES, &n);

			if (st != RR_OK || n < tail) {
				return st != RR_OK ? st : RR_ERR_IO;
			}

			loaded = true;
		}

		if (rr_block_header_decode(s->buf + i, &c) != RR_OK || c.base_offset != want) {
			continue;
		}

		if (rr_block_tail_len(&c, s->aead != NULL) > tail - i - RR_BLOCK_HEADER_BYTES) {
			continue;
		}

		rr_status_t st =
		    rr_block_open(&c, s->buf + i, s->aead, s->buf + i + RR_BLOCK_HEADER_BYTES, &len);

		if (st == RR_OK) {
			*found = true;
			return RR_OK;
		}

		if (st != RR_ERR_CORRUPT) {
			return st;
		}

		loaded = s->aead == NULL;
	}

	return RR_OK;
}

rr_status_t rr_block_scan_next(rr_block_scan_t *s, rr_scan_result_t *res, rr_block_header_t *h,
                               const uint8_t **records, size_t *records_len)
{
	uint64_t remaining = s->file_size - s->pos;
	uint8_t raw[RR_BLOCK_HEADER_BYTES];
	size_t n = 0;

	*res = RR_SCAN_TORN;

	if (s->buf_cap > RR_SCAN_BUF_KEEP_BYTES) {
		rr_block_scan_free(s);
	}

	if (remaining == 0) {
		*res = RR_SCAN_END;
		return RR_OK;
	}

	bool zero = false;
	rr_status_t st = RR_OK;

	if (remaining < RR_BLOCK_HEADER_BYTES) {
		if (s->zero_tail) {
			st = rr_storage_range_zero(s->file, s->pos, s->file_size, s->tag, &zero);
			*res = st == RR_OK && zero ? RR_SCAN_END : RR_SCAN_TORN;
		}

		return st;
	}

	st = rr_file_pread(s->file, raw, sizeof(raw), s->pos, &n);

	if (st != RR_OK || n < sizeof(raw)) {
		return st;
	}

	st = rr_block_header_decode(raw, h);

	if (st != RR_OK) {
		if (all_zero(raw, sizeof(raw))) {
			*res = s->zero_tail ? RR_SCAN_END : RR_SCAN_TORN;
			return RR_OK;
		}

		if (s->zero_tail) {
			rr_status_t zst =
			    rr_storage_range_zero(s->file, s->pos + sizeof(raw), s->file_size, s->tag, &zero);

			return zst == RR_OK && !zero ? st : zst;
		}

		return st;
	}

	size_t tail = rr_block_tail_len(h, s->aead != NULL);
	uint64_t need = RR_BLOCK_HEADER_BYTES + (uint64_t) tail;

	if (remaining < need) {
		s->past_end = true;
		return RR_OK;
	}

	if (s->buf_cap < tail) {
		uint8_t *grown = rr_realloc(s->tag, s->buf, tail);

		if (grown == NULL) {
			return RR_ERR_NOMEM;
		}

		s->buf = grown;
		s->buf_cap = tail;
	}

	st = rr_file_pread(s->file, s->buf, tail, s->pos + RR_BLOCK_HEADER_BYTES, &n);

	if (st != RR_OK || n < tail) {
		return st;
	}

	size_t rec_len;

	st = rr_block_open(h, raw, s->aead, s->buf, &rec_len);

#ifdef RR_TEST_HOOKS
	if (st == RR_OK && test_fail_now()) {
		st = RR_ERR_CRYPTO;
	}
#endif

	if (st != RR_OK) {
		if (st != RR_ERR_CORRUPT) {
			return st;
		}

		bool at_end = s->pos + need == s->file_size;

		if (!s->zero_tail) {
			return at_end ? RR_OK : st;
		}

		if (!at_end) {
			rr_status_t zst =
			    rr_storage_range_zero(s->file, s->pos + need, s->file_size, s->tag, &zero);

			if (zst != RR_OK || !zero) {
				return zst == RR_OK ? st : zst;
			}
		}

		/* A wrong length can reach past the blocks that follow, into the zero tail. */
		bool inside;
		rr_status_t ist = block_inside(s, h, tail, &inside);

		return ist == RR_OK && inside ? st : ist;
	}

	if (h->base_offset != s->next_offset) {
		return RR_ERR_CORRUPT;
	}

	st = s->validate(s, h, s->buf, rec_len);

	if (st != RR_OK) {
		return st;
	}

	s->pos += need;
	s->next_offset += h->record_count;
	*records = s->buf;
	*records_len = rec_len;
	*res = RR_SCAN_BLOCK;
	return RR_OK;
}
