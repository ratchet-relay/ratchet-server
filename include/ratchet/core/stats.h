/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_STATS_H
#define RR_STATS_H

#include <stdatomic.h>
#include <stdint.h>

#include "ratchet/core/macros.h"

#define RR_HIST_BUCKETS 64

/* Each metric owns whole cache lines so writer threads never share a line. */
typedef struct rr_counter {
	_Alignas(RR_CACHELINE) _Atomic uint64_t value;
} rr_counter_t;

typedef struct rr_gauge {
	_Alignas(RR_CACHELINE) _Atomic int64_t value;
} rr_gauge_t;

/* Bucket i counts samples in [2^i, 2^(i+1)). Samples are usually nanoseconds. */
typedef struct rr_histogram {
	_Alignas(RR_CACHELINE) _Atomic uint64_t buckets[RR_HIST_BUCKETS];
	_Atomic uint64_t count;
	_Atomic uint64_t sum;
} rr_histogram_t;

static inline void rr_counter_add(rr_counter_t *c, uint64_t n)
{
	atomic_fetch_add_explicit(&c->value, n, memory_order_relaxed);
}

static inline uint64_t rr_counter_get(const rr_counter_t *c)
{
	return atomic_load_explicit(&c->value, memory_order_relaxed);
}

static inline void rr_gauge_set(rr_gauge_t *g, int64_t v)
{
	atomic_store_explicit(&g->value, v, memory_order_relaxed);
}

static inline void rr_gauge_add(rr_gauge_t *g, int64_t d)
{
	atomic_fetch_add_explicit(&g->value, d, memory_order_relaxed);
}

static inline int64_t rr_gauge_get(const rr_gauge_t *g)
{
	return atomic_load_explicit(&g->value, memory_order_relaxed);
}

void rr_histogram_observe(rr_histogram_t *h, uint64_t sample);
/* Returns the upper bound of the bucket that holds quantile q in [0,1]. */
uint64_t rr_histogram_quantile(const rr_histogram_t *h, double q);

/* Server-wide metrics. Add a field here to add a metric. */
typedef struct rr_stats {
	rr_counter_t msgs_published;
	rr_counter_t bytes_published;
	rr_counter_t txn_begun;
	rr_counter_t txn_committed;
	rr_counter_t txn_rolled_back;
	rr_counter_t txn_timed_out;
	rr_counter_t msgs_delivered;
	rr_counter_t acks_received;
	rr_counter_t fsync_calls;
	rr_counter_t index_entries_written;
	rr_counter_t auth_failures;

	rr_gauge_t open_txns;
	rr_gauge_t connections;
	rr_gauge_t indexer_lag_bytes;
	rr_gauge_t memory_used_bytes;

	rr_histogram_t commit_latency_ns;
	rr_histogram_t fsync_latency_ns;
	rr_histogram_t group_commit_batch_size;
	rr_histogram_t delivery_latency_ns;
} rr_stats_t;

rr_stats_t *rr_stats_global(void);

#endif
