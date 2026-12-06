/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/config/config_memory.h"

#include <stdarg.h>
#include <stdio.h>

#include "ratchet/core/macros.h"

RR_PRINTF_LIKE(3, 4)
static rr_status_t fail(char *err, size_t err_len, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(err, err_len, fmt, ap);
	va_end(ap);

	return RR_ERR_INVALID;
}

rr_status_t rr_config_memory_plan(const rr_global_config_t *g, uint64_t detected,
                                  uint64_t available, rr_memory_plan_t *plan, char *err,
                                  size_t err_len)
{
	bool auto_total = g->total_allocated_memory == 0;
	bool auto_pool = g->total_extension_memory == 0;

	if (detected == 0 && (auto_total || auto_pool)) {
		return fail(err, err_len,
		            "cannot detect the memory of this machine: set total_allocated_memory and "
		            "total_extension_memory to sizes (total_allocated_memory = %s, "
		            "total_extension_memory = %s)",
		            auto_total ? "auto" : "set", auto_pool ? "auto" : "set");
	}

	uint64_t total = auto_total ? detected / 4u * 3u : g->total_allocated_memory;

	if (total < RR_TOTAL_MEMORY_MIN) {
		return fail(err, err_len,
		            "total_allocated_memory must be at least 256 MB (total_allocated_memory = %s, "
		            "%llu bytes)",
		            auto_total ? "auto" : "set", (unsigned long long) total);
	}

	if (detected != 0 && total > detected) {
		return fail(err, err_len,
		            "total_allocated_memory is larger than the memory of this machine "
		            "(total_allocated_memory = %llu bytes, memory = %llu bytes)",
		            (unsigned long long) total, (unsigned long long) detected);
	}

	uint64_t pool = g->total_extension_memory;

	if (auto_pool) {
		pool = total / 10u;
		pool = pool < RR_EXT_POOL_FLOOR ? RR_EXT_POOL_FLOOR : pool;
	}

	if (pool >= total) {
		return fail(err, err_len,
		            "total_extension_memory must be smaller than total_allocated_memory "
		            "(total_extension_memory = %llu bytes, total_allocated_memory = %llu bytes)",
		            (unsigned long long) pool, (unsigned long long) total);
	}

	plan->total = total;
	plan->pool = pool;
	plan->over_available = available != 0 && total > available;
	return RR_OK;
}
