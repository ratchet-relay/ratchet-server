/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/platform/region.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static int test_reserve(void)
{
	rr_region_t r;
	size_t page = rr_region_page_bytes();

	CHECK(page >= 4096u && (page & (page - 1u)) == 0);
	CHECK(rr_region_reserve(&r, 1) == RR_OK);

	/* Rounded up to a page, with one guard page before and one after. */
	CHECK(r.bytes == page && r.base == (uint8_t *) r.map + page);
	CHECK(r.map_bytes == 3u * page);
	rr_region_release(&r);
	CHECK(r.base == NULL && r.map == NULL);
	rr_region_release(&r);

	CHECK(rr_region_reserve(&r, 0) == RR_ERR_INVALID && r.base == NULL);
	CHECK(rr_region_reserve(&r, SIZE_MAX) == RR_ERR_INVALID);
	return 0;
}

static int test_commit(void)
{
	rr_region_t r;
	size_t page = rr_region_page_bytes();

	CHECK(rr_region_reserve(&r, 4u * page) == RR_OK && r.bytes == 4u * page);

	/* Commit the middle two pages: they take writes. */
	CHECK(rr_region_commit(&r, page, 2u * page) == RR_OK);
	memset(r.base + page, 0x5a, 2u * page);

	/* Give the first of them back and take it again: it comes back as zero pages. */
	CHECK(rr_region_decommit(&r, page, page) == RR_OK);
	CHECK(rr_region_commit(&r, page, page) == RR_OK);

	for (size_t i = 0; i < page; i++) {
		CHECK(r.base[page + i] == 0);
	}

	CHECK(r.base[2u * page] == 0x5a);

	/* Bad ranges and unaligned arguments are refused, and zero bytes is a no-op. */
	CHECK(rr_region_commit(&r, 1, page) == RR_ERR_INVALID);
	CHECK(rr_region_commit(&r, 0, page + 1u) == RR_ERR_INVALID);
	CHECK(rr_region_commit(&r, 3u * page, 2u * page) == RR_ERR_INVALID);
	CHECK(rr_region_commit(&r, 5u * page, 0) == RR_ERR_INVALID);
	CHECK(rr_region_commit(&r, 4u * page, 0) == RR_OK);
	CHECK(rr_region_decommit(&r, 0, 5u * page) == RR_ERR_INVALID);
	CHECK(rr_region_decommit(&r, 0, 0) == RR_OK);

	rr_region_release(&r);
	CHECK(rr_region_commit(&r, 0, page) == RR_ERR_INVALID);
	return 0;
}

int main(void)
{
	return test_reserve() != 0 || test_commit() != 0 ? 1 : 0;
}
