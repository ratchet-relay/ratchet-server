/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_CONFIG_MEMORY_H
#define RR_CONFIG_MEMORY_H

#include <stdbool.h>
#include <stdint.h>

#include "ratchet/config/config.h"

typedef struct rr_memory_plan {
	uint64_t total;      /* resolved total_allocated_memory */
	uint64_t pool;       /* resolved total_extension_memory, below total */
	bool over_available; /* total is larger than the memory available now */
} rr_memory_plan_t;

/*
 * Resolve the two memory settings against the detected memory and check them. The settings stay
 * as read (0 means auto). detected and available are bytes, 0 when unknown: auto then fails and
 * an explicit value skips the checks against the machine. An error names the setting and value.
 */
rr_status_t rr_config_memory_plan(const rr_global_config_t *g, uint64_t detected,
                                  uint64_t available, rr_memory_plan_t *plan, char *err,
                                  size_t err_len);

#endif
