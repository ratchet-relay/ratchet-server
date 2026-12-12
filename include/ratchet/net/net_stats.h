/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_NET_STATS_H
#define RR_NET_STATS_H

/* Node-connection counters for rr_bench. Without RR_BENCH the macros are empty. */

#ifdef RR_BENCH

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Totals since the process started, over every node connection of every server in it. */
typedef struct rr_net_stats {
	uint64_t frames;      /* frames written whole, fragments included */
	uint64_t frame_bytes; /* their header and body bytes, before TLS */
	uint64_t fragments;   /* frames that carry part of a large message */
	uint64_t queue_peak;  /* the most bytes one connection's send queue held */
} rr_net_stats_t;

/* Callable from any thread. Each value is exact once the connection threads are idle. */
void rr_net_stats_get(rr_net_stats_t *out);

void rr_net_stats_frame(size_t bytes, bool fragment);
void rr_net_stats_queued(uint64_t bytes);

#define RR_NET_COUNT_FRAME(bytes, fragment) rr_net_stats_frame(bytes, fragment)
#define RR_NET_COUNT_QUEUED(bytes) rr_net_stats_queued(bytes)

#else

#define RR_NET_COUNT_FRAME(bytes, fragment) ((void) 0)
#define RR_NET_COUNT_QUEUED(bytes) ((void) 0)

#endif

#endif
