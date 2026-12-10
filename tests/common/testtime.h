/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RRT_TESTTIME_H
#define RRT_TESTTIME_H

#include <stdbool.h>
#include <stdint.h>

#define RRT_TIME_SCALE_MAX 10u

/*
 * base_ms times RR_TEST_TIME_SCALE (1 to RRT_TIME_SCALE_MAX, default 1), for how long a test waits
 * for something to happen. Never for a window in which something must not happen, nor for a
 * timing the server is configured with. A bad RR_TEST_TIME_SCALE ends the process with exit 2.
 */
uint64_t rrt_ms(uint64_t base_ms);

/* For a poll loop of n tries with a fixed sleep: n scaled as rrt_ms scales a wait. */
int rrt_tries(int n);

/*
 * RR_TEST_REAL_CLOCK=1: a case that holds the server clock runs on the real clock instead. Unset
 * or 0 is false. Any other value ends the process with exit 2.
 */
bool rrt_real_clock(void);

/* The lease cases of server_cluster take 2,400 to 9,400 steps (measured): 5 to 19 stalls each. */
#define RRT_STALL_EVERY 500u

typedef struct rrt_stall {
	uint64_t ms;    /* the length of one stall */
	uint64_t seed;  /* of the generator that picks the steps */
	uint64_t every; /* one stall per this many steps, on average */
} rrt_stall_t;

/*
 * RR_TEST_STALL=<ms>,<seed>[,<every>]: the test thread sleeps <ms> at seeded random steps, as a
 * stalled runner does. False when unset. ms is 1 to 60000 and every is 1 to 1000000 (default
 * RRT_STALL_EVERY). A bad value ends the process with exit 2.
 */
bool rrt_stall(rrt_stall_t *out);

/* The next value of the stall generator: true when this step stalls. */
bool rrt_stall_due(rrt_stall_t *s);

#endif
