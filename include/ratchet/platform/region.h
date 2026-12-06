/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_REGION_H
#define RR_REGION_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"

/*
 * One reserved range of address space. Every page is inaccessible until it is committed. A guard
 * page that stays inaccessible lies before and after the range. The caller owns the struct. No
 * call locks: the caller serializes calls on one region.
 */
typedef struct rr_region {
	uint8_t *base; /* first byte of the usable range, page aligned */
	size_t bytes;  /* size of the usable range, a multiple of the page size */
	void *map;     /* the whole mapping, with the guard pages */
	size_t map_bytes;
} rr_region_t;

/* The size of a page of memory. */
size_t rr_region_page_bytes(void);

/* Reserve at least bytes (rounded up to whole pages). Nothing is committed. */
rr_status_t rr_region_reserve(rr_region_t *r, size_t bytes);

/* Make [offset, offset + bytes) readable and writable, as zero pages. Both are page aligned. */
rr_status_t rr_region_commit(rr_region_t *r, size_t offset, size_t bytes);

/* Give the pages back to the system and make them inaccessible again. Same alignment rule. */
rr_status_t rr_region_decommit(rr_region_t *r, size_t offset, size_t bytes);

/* Unmap everything. Safe on a struct that reserved nothing. */
void rr_region_release(rr_region_t *r);

#endif
