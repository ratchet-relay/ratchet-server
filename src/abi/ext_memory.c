/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "ext_manager_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/clock.h"

#define WARN_GAP_US 1000000u
#define POOL_WARN_PERCENT 80u

static _Atomic uint64_t g_last_denied_us;
static _Atomic uint64_t g_last_high_us;

/* True at most once a second for each limiter. Nothing is shared with the allocation path. */
static bool rate_ok(_Atomic uint64_t *last)
{
	uint64_t now = 0;

	if (rr_clock_monotonic_us(&now) != RR_OK) {
		return false;
	}

	now++;

	uint64_t prev = atomic_load_explicit(last, memory_order_relaxed);

	if (prev != 0 && now - prev < WARN_GAP_US) {
		return false;
	}

	return atomic_compare_exchange_strong_explicit(last, &prev, now, memory_order_relaxed,
	                                               memory_order_relaxed);
}

static void fmt_size(char *out, size_t cap, uint64_t bytes)
{
	if (bytes >= (1ull << 20)) {
		snprintf(out, cap, "%llu.%llu MB", (unsigned long long) (bytes >> 20),
		         (unsigned long long) (((bytes & ((1ull << 20) - 1u)) * 10u) >> 20));
	} else {
		snprintf(out, cap, "%llu KB", (unsigned long long) (bytes / 1024u));
	}
}

static void pool_text(char *out, size_t cap)
{
	rr_mem_stats_t e;
	char used[24];
	char limit[24];

	rr_mem_get_stats(RR_MEM_EXT, &e);
	fmt_size(used, sizeof(used), e.used_bytes);

	if (e.limit_bytes == 0) {
		snprintf(out, cap, "pool %s, no limit", used);
		return;
	}

	fmt_size(limit, sizeof(limit), e.limit_bytes);
	snprintf(out, cap, "pool %s of %s", used, limit);
}

static void note(rr_log_level_t level, const ext_slot_t *s, const char *what, uint64_t bytes,
                 bool plus)
{
	char amount[24];
	char total[24];
	char pool[64];

	fmt_size(amount, sizeof(amount), bytes);
	fmt_size(total, sizeof(total), atomic_load_explicit(&s->mem.used, memory_order_relaxed));
	pool_text(pool, sizeof(pool));
	RR_LOG(level, "extension %s %s %c%s, now %s (%s)", s->name, what, plus ? '+' : '-', amount,
	       total, pool);
}

/* One line with the total of every published extension, when the pool is nearly full. */
static void warn_pool_high(const ext_slot_t *s)
{
	rr_mem_stats_t e;

	rr_mem_get_stats(RR_MEM_EXT, &e);

	if (e.limit_bytes == 0 || e.used_bytes * 100u < e.limit_bytes * POOL_WARN_PERCENT ||
	    !rate_ok(&g_last_high_us)) {
		return;
	}

	char line[400];
	char used[24];
	char limit[24];
	size_t pos = 0;
	const struct rr_ext_manager *m = s->owner;
	size_t n = atomic_load_explicit(&m->published, memory_order_acquire);
	bool self_listed = false;

	fmt_size(used, sizeof(used), e.used_bytes);
	fmt_size(limit, sizeof(limit), e.limit_bytes);
	pos =
	    (size_t) snprintf(line, sizeof(line), "the extension pool is %llu%% used, %s of %s:",
	                      (unsigned long long) (e.used_bytes * 100u / e.limit_bytes), used, limit);

	for (size_t i = 0; i <= n && pos < sizeof(line); i++) {
		const ext_slot_t *x = i < n ? &m->slots[i] : s;
		char size[24];

		if (i == n && self_listed) {
			break;
		}

		self_listed = self_listed || x == s;
		fmt_size(size, sizeof(size), atomic_load_explicit(&x->mem.used, memory_order_relaxed));
		pos += (size_t) snprintf(line + pos, sizeof(line) - pos, "%s %s %s", i > 0 ? "," : "",
		                         x->name, size);
	}

	RR_LOG_WARN("%s", line);
}

void rr_ext_mem_add(ext_slot_t *s, uint64_t bytes, uint64_t allocs, bool debug)
{
	ext_mem_t *c = &s->mem;
	uint64_t now = atomic_fetch_add_explicit(&c->used, bytes, memory_order_relaxed) + bytes;
	uint64_t peak = atomic_load_explicit(&c->peak, memory_order_relaxed);

	while (now > peak && !atomic_compare_exchange_weak_explicit(
	                         &c->peak, &peak, now, memory_order_relaxed, memory_order_relaxed)) {
	}

	atomic_fetch_add_explicit(&c->allocs, allocs, memory_order_relaxed);

	if (bytes == 0) {
		return;
	}

	if (debug) {
		note(RR_LOG_DEBUG, s, "memory", bytes, true);
	} else if (rr_log_enabled(RR_LOG_TRACE)) {
		note(RR_LOG_TRACE, s, "memory", bytes, true);
	}

	warn_pool_high(s);
}

void rr_ext_mem_sub(ext_slot_t *s, uint64_t bytes, bool debug)
{
	atomic_fetch_sub_explicit(&s->mem.used, bytes, memory_order_relaxed);

	if (bytes == 0) {
		return;
	}

	if (debug) {
		note(RR_LOG_DEBUG, s, "memory", bytes, false);
	} else if (rr_log_enabled(RR_LOG_TRACE)) {
		note(RR_LOG_TRACE, s, "memory", bytes, false);
	}
}

void rr_ext_mem_denied(ext_slot_t *s, uint64_t size)
{
	atomic_fetch_add_explicit(&s->mem.denied, 1, memory_order_relaxed);

	if (!rate_ok(&g_last_denied_us)) {
		return;
	}

	char want[24];
	char total[24];
	char pool[64];

	fmt_size(want, sizeof(want), size);
	fmt_size(total, sizeof(total), atomic_load_explicit(&s->mem.used, memory_order_relaxed));
	pool_text(pool, sizeof(pool));
	RR_LOG_WARN("extension %s memory request of %s denied, its total is %s (%s)", s->name, want,
	            total, pool);
}

void rr_ext_mem_call(const ext_slot_t *s, const char *call, uint64_t size)
{
	if (!rr_log_enabled(RR_LOG_TRACE)) {
		return;
	}

	char amount[24];
	char total[24];
	char pool[64];

	fmt_size(amount, sizeof(amount), size);
	fmt_size(total, sizeof(total), atomic_load_explicit(&s->mem.used, memory_order_relaxed));
	pool_text(pool, sizeof(pool));
	RR_LOG_TRACE("extension %s %s %s, now %s (%s)", s->name, call, amount, total, pool);
}

bool rr_ext_mem_stats(const rr_ext_manager_t *m, size_t index, rr_ext_mem_stats_t *out)
{
	if (m == NULL || index >= atomic_load_explicit(&m->published, memory_order_acquire)) {
		return false;
	}

	const ext_mem_t *c = &m->slots[index].mem;

	out->used_bytes = atomic_load_explicit(&c->used, memory_order_relaxed);
	out->peak_bytes = atomic_load_explicit(&c->peak, memory_order_relaxed);
	out->alloc_calls = atomic_load_explicit(&c->allocs, memory_order_relaxed);
	out->denied_calls = atomic_load_explicit(&c->denied, memory_order_relaxed);
	return true;
}
