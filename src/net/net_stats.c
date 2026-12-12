/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>

#include "ratchet/core/macros.h"
#include "ratchet/net/net_stats.h"

typedef struct net_counters {
	_Alignas(RR_CACHELINE) _Atomic uint64_t frames;
	_Atomic uint64_t frame_bytes;
	_Atomic uint64_t fragments;
	_Atomic uint64_t queue_peak;
} net_counters_t;

static net_counters_t counters;

void rr_net_stats_frame(size_t bytes, bool fragment)
{
	atomic_fetch_add_explicit(&counters.frames, 1u, memory_order_relaxed);
	atomic_fetch_add_explicit(&counters.frame_bytes, (uint64_t) bytes, memory_order_relaxed);

	if (fragment) {
		atomic_fetch_add_explicit(&counters.fragments, 1u, memory_order_relaxed);
	}
}

void rr_net_stats_queued(uint64_t bytes)
{
	uint64_t peak = atomic_load_explicit(&counters.queue_peak, memory_order_relaxed);

	while (bytes > peak &&
	       !atomic_compare_exchange_weak_explicit(&counters.queue_peak, &peak, bytes,
	                                              memory_order_relaxed, memory_order_relaxed)) {
	}
}

void rr_net_stats_get(rr_net_stats_t *out)
{
	out->frames = atomic_load_explicit(&counters.frames, memory_order_relaxed);
	out->frame_bytes = atomic_load_explicit(&counters.frame_bytes, memory_order_relaxed);
	out->fragments = atomic_load_explicit(&counters.fragments, memory_order_relaxed);
	out->queue_peak = atomic_load_explicit(&counters.queue_peak, memory_order_relaxed);
}
