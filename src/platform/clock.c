/* SPDX-License-Identifier: Apache-2.0 */

#include <sys/resource.h>
#include <time.h>

#include "ratchet/platform/clock.h"

rr_status_t rr_clock_realtime_us(uint64_t *out)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_REALTIME, &ts) != 0 || ts.tv_sec < 0) {
		return RR_ERR_IO;
	}

	*out = (uint64_t) ts.tv_sec * 1000000u + (uint64_t) ts.tv_nsec / 1000u;
	return RR_OK;
}

void rr_clock_sleep_ms(uint32_t ms)
{
	struct timespec ts;

	ts.tv_sec = (time_t) (ms / 1000u);
	ts.tv_nsec = (long) (ms % 1000u) * 1000000L;

	while (nanosleep(&ts, &ts) != 0) {
	}
}

void rr_clock_sleep_us(uint64_t us)
{
	struct timespec ts;

	ts.tv_sec = (time_t) (us / 1000000u);
	ts.tv_nsec = (long) (us % 1000000u) * 1000L;

	while (nanosleep(&ts, &ts) != 0) {
	}
}

rr_status_t rr_clock_monotonic_us(uint64_t *out)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0 || ts.tv_sec < 0) {
		return RR_ERR_IO;
	}

	*out = (uint64_t) ts.tv_sec * 1000000u + (uint64_t) ts.tv_nsec / 1000u;
	return RR_OK;
}

static uint64_t tv_us(const struct timeval *tv)
{
	return (uint64_t) tv->tv_sec * 1000000u + (uint64_t) tv->tv_usec;
}

rr_status_t rr_clock_cpu_us(uint64_t *user_us, uint64_t *sys_us)
{
	struct rusage ru;

	if (getrusage(RUSAGE_SELF, &ru) != 0 || ru.ru_utime.tv_sec < 0 || ru.ru_stime.tv_sec < 0) {
		return RR_ERR_IO;
	}

	*user_us = tv_us(&ru.ru_utime);
	*sys_us = tv_us(&ru.ru_stime);
	return RR_OK;
}

rr_status_t rr_clock_thread_cpu_us(uint64_t *out)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0 || ts.tv_sec < 0) {
		return RR_ERR_IO;
	}

	*out = (uint64_t) ts.tv_sec * 1000000u + (uint64_t) ts.tv_nsec / 1000u;
	return RR_OK;
}
