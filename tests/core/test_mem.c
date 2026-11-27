#include <stdio.h>
#include <string.h>

#include "core/mem.h"
#include "core/stats.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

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
	return 0;
}
