/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RRT_TESTTIME_H
#define RRT_TESTTIME_H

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

#endif
