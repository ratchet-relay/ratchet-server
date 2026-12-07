/* SPDX-License-Identifier: AGPL-3.0-only */

#include "testtime.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

static unsigned scale(void)
{
	/* Every thread computes the same value, so a relaxed cache is enough. */
	static _Atomic unsigned cached;
	unsigned have = atomic_load_explicit(&cached, memory_order_relaxed);

	if (have != 0) {
		return have;
	}

	const char *s = getenv("RR_TEST_TIME_SCALE");
	char *end = NULL;
	unsigned long v = 1;

	if (s != NULL && s[0] != '\0') {
		v = strtoul(s, &end, 10);

		if (*end != '\0' || v < 1 || v > RRT_TIME_SCALE_MAX) {
			fprintf(stderr, "RR_TEST_TIME_SCALE must be 1 to %u, not '%s'\n", RRT_TIME_SCALE_MAX,
			        s);
			exit(2);
		}
	}

	atomic_store_explicit(&cached, (unsigned) v, memory_order_relaxed);
	return (unsigned) v;
}

uint64_t rrt_ms(uint64_t base_ms)
{
	return base_ms * scale();
}

int rrt_tries(int n)
{
	return n * (int) scale();
}
