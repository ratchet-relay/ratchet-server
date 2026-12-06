/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/stats.h"
#include <stdio.h>

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

int main(void)
{
	rr_stats_t *s = rr_stats_global();
	rr_counter_add(&s->msgs_published, 3);
	CHECK(rr_counter_get(&s->msgs_published) == 3);

	rr_gauge_add(&s->open_txns, 2);
	rr_gauge_add(&s->open_txns, -1);
	CHECK(rr_gauge_get(&s->open_txns) == 1);

	for (int i = 0; i < 100; i++) {
		rr_histogram_observe(&s->commit_latency_ns, 1000);
	}

	rr_histogram_observe(&s->commit_latency_ns, 1000000);
	CHECK(rr_histogram_quantile(&s->commit_latency_ns, 0.5) == 1023);
	CHECK(rr_histogram_quantile(&s->commit_latency_ns, 1.0) >= 1000000);
	return 0;
}
