/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_CLOCK_H
#define RR_CLOCK_H

#include <stdint.h>

#include "ratchet/core/status.h"

/* Wall clock in microseconds since the Unix epoch. It can step back, so callers clamp it. */
rr_status_t rr_clock_realtime_us(uint64_t *out);

/* Monotonic clock in microseconds from an unspecified start. It never steps back. */
rr_status_t rr_clock_monotonic_us(uint64_t *out);

/* CPU time of the whole process in microseconds: user and system, all threads. */
rr_status_t rr_clock_cpu_us(uint64_t *user_us, uint64_t *sys_us);

/* CPU time of the calling thread in microseconds: user and system together. */
rr_status_t rr_clock_thread_cpu_us(uint64_t *out);

/* Block the calling thread for about ms milliseconds. */
void rr_clock_sleep_ms(uint32_t ms);

/* Block the calling thread for at least us microseconds; the system may wake it later. */
void rr_clock_sleep_us(uint64_t us);

#endif
