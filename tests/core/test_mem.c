/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/mem.h"
#include "ratchet/core/stats.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static int test_ext(void)
{
	rr_mem_stats_t s;
	rr_mem_stats_t g;
	int64_t gauge0 = rr_gauge_get(&rr_stats_global()->memory_used_bytes);

	/* The EXT tag is not in the global counter, and the two limits are independent. */
	rr_mem_set_limit(1000);
	rr_mem_set_tag_limit(RR_MEM_EXT, 5000);

	void *e = rr_alloc(RR_MEM_EXT, 3000);
	CHECK(e != NULL);
	CHECK(rr_mem_size(e) == 3000);
	rr_mem_get_total_stats(&g);
	rr_mem_get_stats(RR_MEM_EXT, &s);
	CHECK(g.used_bytes == 0);
	CHECK(s.used_bytes == 3000 + RR_MEM_HEADER_BYTES);
	CHECK(rr_gauge_get(&rr_stats_global()->memory_used_bytes) - gauge0 == (int64_t) s.used_bytes);

	void *m = rr_alloc(RR_MEM_MISC, 900);
	CHECK(m != NULL);
	CHECK(rr_alloc(RR_MEM_MISC, 200) == NULL);
	CHECK(rr_alloc(RR_MEM_EXT, 2000) == NULL);
	rr_mem_get_stats(RR_MEM_EXT, &s);
	CHECK(s.denied_calls == 1);
	rr_mem_get_total_stats(&g);
	CHECK(g.used_bytes == 900 + RR_MEM_HEADER_BYTES);

	/* A realloc of an EXT block follows the same rules. */
	e = rr_realloc(RR_MEM_EXT, e, 4000);
	CHECK(e != NULL && rr_mem_size(e) == 4000);
	CHECK(rr_realloc(RR_MEM_EXT, e, 6000) == NULL && rr_mem_size(e) == 4000);
	rr_mem_get_stats(RR_MEM_EXT, &s);
	CHECK(s.used_bytes == 4000 + RR_MEM_HEADER_BYTES);
	rr_mem_get_total_stats(&g);
	CHECK(g.used_bytes == 900 + RR_MEM_HEADER_BYTES);
	rr_free(e);
	rr_free(m);

	/* A charge counts bytes with no allocation. A refused charge is rolled back. */
	rr_mem_set_tag_limit(RR_MEM_EXT, 1000);
	CHECK(rr_mem_charge(RR_MEM_EXT, 600));
	CHECK(!rr_mem_charge(RR_MEM_EXT, 401));
	rr_mem_get_stats(RR_MEM_EXT, &s);
	CHECK(s.used_bytes == 600);
	CHECK(rr_mem_charge(RR_MEM_EXT, 400));
	rr_mem_uncharge(RR_MEM_EXT, 1000);
	rr_mem_get_stats(RR_MEM_EXT, &s);
	CHECK(s.used_bytes == 0);
	rr_mem_get_total_stats(&g);
	CHECK(g.used_bytes == 0);

	/* A charge on a tag that is in the global counter obeys the global limit and rolls back. */
	CHECK(!rr_mem_charge(RR_MEM_MISC, 1001));
	rr_mem_get_total_stats(&g);
	CHECK(g.used_bytes == 0);
	CHECK(rr_mem_size(NULL) == 0);
	CHECK(rr_gauge_get(&rr_stats_global()->memory_used_bytes) == gauge0);

	rr_mem_set_limit(0);
	rr_mem_set_tag_limit(RR_MEM_EXT, 0);
	return 0;
}

int main(void)
{
	rr_mem_stats_t s;

	void *a = rr_alloc(RR_MEM_NET, 100);
	CHECK(a != NULL);
	rr_mem_get_stats(RR_MEM_NET, &s);
	CHECK(s.used_bytes == 100 + RR_MEM_HEADER_BYTES);
	CHECK(s.alloc_calls == 1);
	CHECK(rr_gauge_get(&rr_stats_global()->memory_used_bytes) == (int64_t) s.used_bytes);

	a = rr_realloc(RR_MEM_NET, a, 300);
	CHECK(a != NULL);
	rr_mem_get_stats(RR_MEM_NET, &s);
	CHECK(s.used_bytes == 300 + RR_MEM_HEADER_BYTES);
	a = rr_realloc(RR_MEM_NET, a, 50);
	rr_mem_get_stats(RR_MEM_NET, &s);
	CHECK(s.used_bytes == 50 + RR_MEM_HEADER_BYTES);
	CHECK(s.peak_bytes == 300 + RR_MEM_HEADER_BYTES);

	rr_free(a);
	rr_mem_get_stats(RR_MEM_NET, &s);
	CHECK(s.used_bytes == 0);
	CHECK(s.free_calls == 1);

	rr_mem_set_tag_limit(RR_MEM_INDEX, 1000);
	void *b = rr_alloc(RR_MEM_INDEX, 900);
	CHECK(b != NULL);
	CHECK(rr_alloc(RR_MEM_INDEX, 200) == NULL);
	rr_mem_get_stats(RR_MEM_INDEX, &s);
	CHECK(s.denied_calls == 1);
	rr_free(b);

	rr_mem_set_tag_limit(RR_MEM_INDEX, 0);
	rr_mem_set_limit(500);
	CHECK(rr_alloc(RR_MEM_MISC, 600) == NULL);
	void *c = rr_zalloc(RR_MEM_MISC, 10, 10);
	CHECK(c != NULL);
	const unsigned char *bytes = c;

	for (size_t i = 0; i < 100; i++) {
		CHECK(bytes[i] == 0);
	}

	CHECK(rr_zalloc(RR_MEM_MISC, SIZE_MAX, 2) == NULL);
	rr_free(c);

	rr_mem_get_total_stats(&s);
	CHECK(s.used_bytes == 0);
	rr_free(NULL);
	rr_mem_set_limit(0);
	return test_ext();
}
