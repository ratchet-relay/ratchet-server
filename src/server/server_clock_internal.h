/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_SERVER_CLOCK_INTERNAL_H
#define RR_SERVER_CLOCK_INTERNAL_H

#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/platform/clock.h"

/*
 * The time of the server's own timers, in microseconds. It is the monotonic clock, except while a
 * test holds it (rr_server_test_clock_hold). It never goes back. Safe from any thread.
 */
#ifdef RR_TEST_HOOKS
rr_status_t rr_srvclock_us(uint64_t *out);
#else
static inline rr_status_t rr_srvclock_us(uint64_t *out)
{
	return rr_clock_monotonic_us(out);
}
#endif

#endif
