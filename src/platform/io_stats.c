/* SPDX-License-Identifier: Apache-2.0 */

#include <stdatomic.h>

#include "ratchet/core/macros.h"
#include "ratchet/platform/io_stats.h"

typedef struct io_counter {
	_Alignas(RR_CACHELINE) _Atomic uint64_t calls;
	_Atomic uint64_t bytes;
} io_counter_t;

static io_counter_t writes;
static io_counter_t reads;
static io_counter_t syncs;

static void count(io_counter_t *c, size_t bytes)
{
	atomic_fetch_add_explicit(&c->calls, 1u, memory_order_relaxed);
	atomic_fetch_add_explicit(&c->bytes, (uint64_t) bytes, memory_order_relaxed);
}

void rr_io_stats_write(size_t bytes)
{
	count(&writes, bytes);
}

void rr_io_stats_read(size_t bytes)
{
	count(&reads, bytes);
}

void rr_io_stats_sync(void)
{
	atomic_fetch_add_explicit(&syncs.calls, 1u, memory_order_relaxed);
}

void rr_io_stats_get(rr_io_stats_t *out)
{
	out->write_calls = atomic_load_explicit(&writes.calls, memory_order_relaxed);
	out->write_bytes = atomic_load_explicit(&writes.bytes, memory_order_relaxed);
	out->read_calls = atomic_load_explicit(&reads.calls, memory_order_relaxed);
	out->read_bytes = atomic_load_explicit(&reads.bytes, memory_order_relaxed);
	out->sync_calls = atomic_load_explicit(&syncs.calls, memory_order_relaxed);
}
