/* SPDX-License-Identifier: Apache-2.0 */

#include <stdbool.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "ratchet/platform/region.h"

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

size_t rr_region_page_bytes(void)
{
	long page = sysconf(_SC_PAGESIZE);

	return page > 0 ? (size_t) page : 4096u;
}

static bool range_ok(const rr_region_t *r, size_t offset, size_t bytes)
{
	size_t page = rr_region_page_bytes();

	return r->base != NULL && offset % page == 0 && bytes % page == 0 && offset <= r->bytes &&
	       bytes <= r->bytes - offset;
}

rr_status_t rr_region_reserve(rr_region_t *r, size_t bytes)
{
	size_t page = rr_region_page_bytes();

	memset(r, 0, sizeof(*r));

	if (bytes == 0 || bytes > SIZE_MAX / 2u) {
		return RR_ERR_INVALID;
	}

	size_t usable = (bytes + page - 1u) / page * page;
	size_t total = usable + 2u * page;
	void *map = mmap(NULL, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (map == MAP_FAILED) {
		return RR_ERR_NOMEM;
	}

	r->map = map;
	r->map_bytes = total;
	r->base = (uint8_t *) map + page;
	r->bytes = usable;
	return RR_OK;
}

rr_status_t rr_region_commit(rr_region_t *r, size_t offset, size_t bytes)
{
	if (!range_ok(r, offset, bytes)) {
		return RR_ERR_INVALID;
	}

	if (bytes == 0) {
		return RR_OK;
	}

	return mprotect(r->base + offset, bytes, PROT_READ | PROT_WRITE) == 0 ? RR_OK : RR_ERR_NOMEM;
}

rr_status_t rr_region_decommit(rr_region_t *r, size_t offset, size_t bytes)
{
	if (!range_ok(r, offset, bytes)) {
		return RR_ERR_INVALID;
	}

	if (bytes == 0) {
		return RR_OK;
	}

	/* A fixed mapping over the pages drops their contents and their access in one call. */
	void *p =
	    mmap(r->base + offset, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);

	return p == MAP_FAILED ? RR_ERR_IO : RR_OK;
}

void rr_region_release(rr_region_t *r)
{
	if (r->map != NULL) {
		munmap(r->map, r->map_bytes);
	}

	memset(r, 0, sizeof(*r));
}
