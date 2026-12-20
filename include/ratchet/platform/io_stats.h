/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_IO_STATS_H
#define RR_IO_STATS_H

/*
 * File I/O counters for rr_bench and the tests. Without RR_BENCH or RR_TEST_HOOKS the macros are
 * empty and nothing is counted.
 */

#if defined(RR_BENCH) || defined(RR_TEST_HOOKS)

#include <stddef.h>
#include <stdint.h>

/*
 * Totals since the process started. Only system calls that succeed count. Preallocation, mapped
 * regions, log lines and sockets are not in here.
 */
typedef struct rr_io_stats {
	uint64_t write_calls;
	uint64_t write_bytes;
	uint64_t read_calls;
	uint64_t read_bytes;
	uint64_t sync_calls; /* files and folders */
} rr_io_stats_t;

/* Callable from any thread. Each value is exact once the threads that do the I/O are idle. */
void rr_io_stats_get(rr_io_stats_t *out);

void rr_io_stats_write(size_t bytes);
void rr_io_stats_read(size_t bytes);
void rr_io_stats_sync(void);

#define RR_IO_COUNT_WRITE(bytes) rr_io_stats_write(bytes)
#define RR_IO_COUNT_READ(bytes) rr_io_stats_read(bytes)
#define RR_IO_COUNT_SYNC() rr_io_stats_sync()

#else

#define RR_IO_COUNT_WRITE(bytes) ((void) 0)
#define RR_IO_COUNT_READ(bytes) ((void) 0)
#define RR_IO_COUNT_SYNC() ((void) 0)

#endif

#endif
