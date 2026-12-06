/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/arena.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

int main(void)
{
	rr_arena_t *a;
	rr_arena_stats_t s;
	CHECK(rr_arena_create(RR_MEM_TXLOG, 256, 0, &a) == RR_OK);

	void *p1 = rr_arena_alloc(a, 10, 1);
	void *p2 = rr_arena_alloc(a, 8, 8);
	void *p3 = rr_arena_alloc(a, 5, 64);
	CHECK(p1 && p2 && p3);
	CHECK(((uintptr_t) p2 & 7u) == 0);
	CHECK(((uintptr_t) p3 & 63u) == 0);
	memset(p1, 1, 10);
	memset(p2, 2, 8);
	memset(p3, 3, 5);
	CHECK(rr_arena_alloc(a, 0, 1) == NULL);
	CHECK(rr_arena_alloc(a, 8, 3) == NULL);

	rr_arena_get_stats(a, &s);
	CHECK(s.chunks == 1 && s.used_bytes == 23);

	void *big = rr_arena_alloc(a, 1000, 16);
	CHECK(big != NULL);
	memset(big, 4, 1000);
	CHECK(rr_arena_alloc(a, 100, 1) != NULL);
	rr_arena_get_stats(a, &s);
	CHECK(s.chunks >= 2);
	uint64_t peak = s.peak_reserved_bytes;

	rr_arena_reset(a);
	rr_arena_get_stats(a, &s);
	CHECK(s.chunks == 1 && s.used_bytes == 0 && s.peak_reserved_bytes == peak);
	CHECK(rr_arena_alloc(a, 200, 8) != NULL);
	rr_arena_destroy(a);

	CHECK(rr_arena_create(RR_MEM_TXLOG, 256, 600, &a) == RR_OK);
	CHECK(rr_arena_alloc(a, 200, 1) != NULL);
	CHECK(rr_arena_alloc(a, 200, 1) != NULL);
	CHECK(rr_arena_alloc(a, 200, 1) == NULL);
	rr_arena_get_stats(a, &s);
	CHECK(s.denied_calls == 1);
	rr_arena_destroy(a);

	rr_mem_stats_t m;
	rr_mem_get_stats(RR_MEM_TXLOG, &m);
	CHECK(m.used_bytes == 0);
	return 0;
}
