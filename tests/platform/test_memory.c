/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>

#include "ratchet/platform/memory.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static int test_meminfo(void)
{
	uint64_t t = 0;
	uint64_t a = 0;
	const char *normal = "MemTotal:       16384 kB\nMemFree:         1000 kB\n"
	                     "MemAvailable:    8192 kB\nBuffers:          100 kB\n";

	CHECK(rr_memory_parse_meminfo(normal, &t, &a) == RR_OK);
	CHECK(t == 16384u * 1024u && a == 8192u * 1024u);

	const char *old = "MemTotal: 2048 kB\nMemFree: 512 kB\n";

	CHECK(rr_memory_parse_meminfo(old, &t, &a) == RR_OK);
	CHECK(t == 2048u * 1024u && a == 512u * 1024u);

	CHECK(rr_memory_parse_meminfo("MemFree: 512 kB\n", &t, &a) == RR_ERR_INVALID);
	CHECK(rr_memory_parse_meminfo("MemTotal: 2048 kB\n", &t, &a) == RR_ERR_INVALID);
	CHECK(rr_memory_parse_meminfo("MemTotal: abc kB\nMemFree: 1 kB\n", &t, &a) == RR_ERR_INVALID);
	CHECK(rr_memory_parse_meminfo("MemTotal: 0 kB\nMemFree: 1 kB\n", &t, &a) == RR_ERR_INVALID);
	CHECK(rr_memory_parse_meminfo("MemTotal: 99999999999999999999 kB\nMemFree: 1 kB\n", &t, &a) ==
	      RR_ERR_INVALID);
	CHECK(rr_memory_parse_meminfo("MemTotal: 18446744073709551615 kB\nMemFree: 1 kB\n", &t, &a) ==
	      RR_ERR_INVALID);
	CHECK(rr_memory_parse_meminfo("", &t, &a) == RR_ERR_INVALID);
	CHECK(rr_memory_parse_meminfo("garbage\n\n:::\n", &t, &a) == RR_ERR_INVALID);
	CHECK(rr_memory_parse_meminfo(NULL, &t, &a) == RR_ERR_INVALID);
	return 0;
}

static int test_cgroup_value(void)
{
	uint64_t v = 0;

	CHECK(rr_memory_parse_cgroup_value("536870912\n", &v) == RR_OK && v == 536870912u);
	CHECK(rr_memory_parse_cgroup_value("max\n", &v) == RR_OK && v == UINT64_MAX);
	CHECK(rr_memory_parse_cgroup_value("  max", &v) == RR_OK && v == UINT64_MAX);
	CHECK(rr_memory_parse_cgroup_value("0", &v) == RR_OK && v == 0);
	CHECK(rr_memory_parse_cgroup_value("", &v) == RR_ERR_INVALID);
	CHECK(rr_memory_parse_cgroup_value("maxx", &v) == RR_ERR_INVALID);
	CHECK(rr_memory_parse_cgroup_value("12abc", &v) == RR_ERR_INVALID);
	CHECK(rr_memory_parse_cgroup_value("-5", &v) == RR_ERR_INVALID);
	CHECK(rr_memory_parse_cgroup_value("99999999999999999999999", &v) == RR_ERR_INVALID);
	CHECK(rr_memory_parse_cgroup_value(NULL, &v) == RR_ERR_INVALID);
	return 0;
}

static int test_detect(void)
{
	uint64_t t = 0;
	uint64_t a = 0;

	CHECK(rr_memory_detect(&t, &a) == RR_OK);
	CHECK(t >= 64u * 1024u * 1024u);
	CHECK(a <= t);
	return 0;
}

int main(void)
{
	CHECK(test_meminfo() == 0);
	CHECK(test_cgroup_value() == 0);
	CHECK(test_detect() == 0);
	return 0;
}
