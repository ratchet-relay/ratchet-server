/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_PROC_STATS_H
#define RR_PROC_STATS_H

/* Process counters for rr_bench and the tests. Only in a build with RR_BENCH or RR_TEST_HOOKS. */

#if defined(RR_BENCH) || defined(RR_TEST_HOOKS)

#include <stdint.h>

#include "ratchet/core/status.h"

typedef struct rr_proc_stats {
	uint64_t threads;         /* running now */
	uint64_t ctx_voluntary;   /* since the process started: waits that gave up the CPU */
	uint64_t ctx_involuntary; /* since the process started: preemptions */
} rr_proc_stats_t;

rr_status_t rr_proc_stats_get(rr_proc_stats_t *out);

#endif

#endif
