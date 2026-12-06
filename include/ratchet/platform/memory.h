/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_MEMORY_H
#define RR_MEMORY_H

#include <stdint.h>

#include "ratchet/core/status.h"

/*
 * Memory the server may use: the smaller of the physical memory and the cgroup limit.
 * available is the figure free now, and is best effort on macOS. RR_ERR_IO when unreadable.
 */
rr_status_t rr_memory_detect(uint64_t *total, uint64_t *available);

/*
 * Text parsers, split out so a test can feed strings.
 * meminfo: the text of /proc/meminfo. MemTotal is required. available is MemAvailable, else
 * MemFree. Values are in KB. RR_ERR_INVALID when MemTotal is missing or a value is not a number.
 */
rr_status_t rr_memory_parse_meminfo(const char *text, uint64_t *total, uint64_t *available);

/* A cgroup file: a decimal number, or "max" (gives UINT64_MAX). Trailing white space is allowed. */
rr_status_t rr_memory_parse_cgroup_value(const char *text, uint64_t *value);

#endif
