/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RRT_TESTSTATE_H
#define RRT_TESTSTATE_H

#include <stdbool.h>
#include <stdint.h>

#include "ratchet/core/mem.h"

/* The state that every server of a test process shares, which a case must leave as it found. */
typedef struct rrt_state {
	uint64_t used[RR_MEM_TAG_COUNT];
	uint64_t limit[RR_MEM_TAG_COUNT];
	bool hooks_active;
} rrt_state_t;

void rrt_state_take(rrt_state_t *out);

/* 0 when the state is as before; else prints each difference, naming the case, and returns 1. */
int rrt_state_check(const rrt_state_t *before, const char *case_name);

#endif
