/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/core/stats.h"

#include "ratchet/core/bits.h"

static rr_stats_t g_stats;

rr_stats_t *rr_stats_global(void)
{
	return &g_stats;
}

void rr_histogram_observe(rr_histogram_t *h, uint64_t sample)
{
	atomic_fetch_add_explicit(&h->buckets[rr_log2_u64(sample)], 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&h->count, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&h->sum, sample, memory_order_relaxed);
}

uint64_t rr_histogram_quantile(const rr_histogram_t *h, double q)
{
	uint64_t total = atomic_load_explicit(&h->count, memory_order_relaxed);

	if (total == 0) {
		return 0;
	}

	double target = q * (double) total;
	uint64_t seen = 0;

	for (unsigned i = 0; i < RR_HIST_BUCKETS; i++) {
		seen += atomic_load_explicit(&h->buckets[i], memory_order_relaxed);

		if ((double) seen >= target) {
			return i >= 63 ? UINT64_MAX : (1ULL << (i + 1)) - 1;
		}
	}

	return UINT64_MAX;
}
