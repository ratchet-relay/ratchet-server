/* SPDX-License-Identifier: AGPL-3.0-only */

#include "testtime.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

bool rrt_real_clock(void)
{
	const char *s = getenv("RR_TEST_REAL_CLOCK");

	if (s == NULL || s[0] == '\0' || (s[0] == '0' && s[1] == '\0')) {
		return false;
	}

	if (s[0] != '1' || s[1] != '\0') {
		fprintf(stderr, "RR_TEST_REAL_CLOCK must be 0 or 1, not '%s'\n", s);
		exit(2);
	}

	return true;
}

/* One number of the list in *s, which ends at stop. Moves *s behind it. */
static bool stall_number(const char **s, char stop, uint64_t min, uint64_t max, uint64_t *out)
{
	char *end = NULL;

	if ((*s)[0] < '0' || (*s)[0] > '9') {
		return false;
	}

	unsigned long long v = strtoull(*s, &end, 10);

	if (*end != stop || v < min || v > max) {
		return false;
	}

	*out = v;
	*s = stop == '\0' ? end : end + 1;
	return true;
}

bool rrt_stall(rrt_stall_t *out)
{
	const char *env = getenv("RR_TEST_STALL");
	const char *s = env;

	if (s == NULL || s[0] == '\0') {
		return false;
	}

	out->every = RRT_STALL_EVERY;

	bool ok = stall_number(&s, ',', 1, 60000, &out->ms);
	bool more = ok && strchr(s, ',') != NULL;

	ok = ok && stall_number(&s, more ? ',' : '\0', 0, UINT64_MAX, &out->seed);
	ok = ok && (!more || stall_number(&s, '\0', 1, 1000000, &out->every));

	if (!ok) {
		fprintf(stderr,
		        "RR_TEST_STALL must be <ms>,<seed>[,<every>] (ms 1 to 60000, every 1 to "
		        "1000000), not '%s'\n",
		        env);
		exit(2);
	}

	return true;
}

bool rrt_stall_due(rrt_stall_t *s)
{
	/* splitmix64: any seed works, 0 included. */
	uint64_t z = (s->seed += 0x9e3779b97f4a7c15ull);

	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
	z ^= z >> 31;
	return z % s->every == 0;
}
