#include <time.h>

#include "platform/clock.h"

rr_status_t rr_clock_realtime_us(uint64_t *out)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_REALTIME, &ts) != 0 || ts.tv_sec < 0) {
		return RR_ERR_IO;
	}

	*out = (uint64_t) ts.tv_sec * 1000000u + (uint64_t) ts.tv_nsec / 1000u;
	return RR_OK;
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
