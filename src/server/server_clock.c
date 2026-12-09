/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>

#include "ratchet/server/server.h"
#include "server_clock_internal.h"

/* Written by the one test thread that holds the clock. Read by every thread of every server. */
static _Atomic uint64_t g_held_us;  /* the time while held, 0 when the clock is not held */
static _Atomic uint64_t g_ahead_us; /* how far the timers are ahead of the monotonic clock */

rr_status_t rr_srvclock_us(uint64_t *out)
{
	uint64_t held = atomic_load(&g_held_us);

	if (held != 0) {
		*out = held;
		return RR_OK;
	}

	rr_status_t st = rr_clock_monotonic_us(out);

	*out += atomic_load(&g_ahead_us);
	return st;
}

void rr_server_test_clock_hold(bool on)
{
	uint64_t held = atomic_load(&g_held_us);
	uint64_t now = 0;

	if (on == (held != 0) || rr_srvclock_us(&now) != RR_OK) {
		return;
	}

	if (on) {
		atomic_store(&g_held_us, now);
		return;
	}

	uint64_t real = 0;

	/* The held time may be ahead of the monotonic clock: the timers go on from it, not back. */
	if (rr_clock_monotonic_us(&real) == RR_OK && held > real + atomic_load(&g_ahead_us)) {
		atomic_store(&g_ahead_us, held - real);
	}

	atomic_store(&g_held_us, 0);
}

void rr_server_test_clock_advance(uint64_t us)
{
	uint64_t held = atomic_load(&g_held_us);

	if (held != 0) {
		atomic_store(&g_held_us, held + us);
	}
}

rr_status_t rr_server_test_clock_us(uint64_t *us)
{
	return rr_srvclock_us(us);
}
