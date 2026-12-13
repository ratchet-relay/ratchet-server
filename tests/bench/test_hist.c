/* SPDX-License-Identifier: AGPL-3.0-only */

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rr_bench.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static bench_hist_t h;
static bench_hist_t a;
static bench_hist_t b;
static bench_interval_t iv;

static int test_bounds(void)
{
	for (uint32_t i = 0; i < BENCH_HIST_BUCKETS; i++) {
		uint64_t lower = bench_hist_lower(i);

		CHECK(bench_hist_index(lower) == i);

		if (i > 0) {
			CHECK(lower > bench_hist_lower(i - 1u));
			CHECK(bench_hist_index(lower - 1u) == i - 1u);
		}
	}

	CHECK(bench_hist_lower(256) == 256 && bench_hist_lower(384) == 512);
	CHECK(bench_hist_index(BENCH_HIST_TOP - 1u) == BENCH_HIST_BUCKETS - 1u);
	return 0;
}

/* Every value below the top lies at most 1/128 of its bucket's lower bound above that bound. */
static int test_precision(void)
{
	for (uint64_t v = 1; v < BENCH_HIST_TOP; v++) {
		uint64_t lower = bench_hist_lower(bench_hist_index(v));

		if (lower > v || (v - lower) * 128u >= lower) {
			fprintf(stderr, "FAIL value %" PRIu64 " lower %" PRIu64 "\n", v, lower);
			return 1;
		}
	}

	return 0;
}

static uint64_t pct(uint32_t ppm)
{
	return bench_hist_percentile(&h, ppm);
}

static int test_percentiles(void)
{
	memset(&h, 0, sizeof(h));
	CHECK(pct(500000) == 0);

	bench_hist_record(&h, 1000);
	CHECK(h.count == 1 && h.min == 1000 && h.max == 1000 && h.sum == 1000);
	CHECK(pct(0) == 1000 && pct(500000) == 1000 && pct(1000000) == 1000);

	/* The bound of 1001 is 1000: a percentile is never below min. */
	memset(&h, 0, sizeof(h));
	bench_hist_record(&h, 1001);
	CHECK(pct(500000) == 1001);

	memset(&h, 0, sizeof(h));

	for (int i = 0; i < 7; i++) {
		bench_hist_record(&h, 5);
	}

	CHECK(pct(500000) == 5 && pct(999900) == 5 && h.min == 5 && h.max == 5);

	/* The rank is rounded up: the 50th percentile of 3 values is the second one. */
	memset(&h, 0, sizeof(h));
	bench_hist_record(&h, 30);
	bench_hist_record(&h, 10);
	bench_hist_record(&h, 20);
	CHECK(pct(500000) == 20 && pct(333333) == 10 && pct(333334) == 20 && pct(1) == 10);
	CHECK(h.min == 10 && h.max == 30 && h.sum == 60);

	memset(&h, 0, sizeof(h));

	for (uint64_t v = 1; v <= 1000000u; v++) {
		bench_hist_record(&h, v);
	}

	CHECK(pct(500000) == 499712 && pct(900000) == 897024 && pct(990000) == 987136);
	CHECK(pct(999000) == 995328 && pct(999900) == 999424 && pct(1000000) == 1000000);

	memset(&h, 0, sizeof(h));

	for (int i = 0; i < 900; i++) {
		bench_hist_record(&h, 100);
	}

	for (int i = 0; i < 100; i++) {
		bench_hist_record(&h, 10000);
	}

	CHECK(pct(500000) == 100 && pct(900000) == 100 && pct(901000) == 9984 && pct(990000) == 9984);
	CHECK(h.max == 10000);

	/* A count near 2^64: the rank has no product above 64 bits. */
	memset(&h, 0, sizeof(h));
	h.buckets[5] = UINT64_MAX - 1u;
	h.buckets[6] = 1;
	h.count = UINT64_MAX;
	h.min = 5;
	h.max = 6;
	CHECK(pct(999999) == 5 && pct(1000000) == 6);
	return 0;
}

static int test_overflow(void)
{
	memset(&h, 0, sizeof(h));
	bench_hist_record(&h, BENCH_HIST_TOP - 1u);
	bench_hist_record(&h, BENCH_HIST_TOP);
	CHECK(h.count == 2 && h.overflow == 1 && h.max == BENCH_HIST_TOP);
	CHECK(h.buckets[BENCH_HIST_BUCKETS - 1u] == 1);
	CHECK(pct(500000) == BENCH_HIST_TOP - 1u);
	CHECK(pct(990000) == BENCH_HIST_TOP);

	memset(&h, 0, sizeof(h));
	bench_hist_record(&h, UINT64_MAX);
	CHECK(h.count == 1 && h.overflow == 1 && h.min == UINT64_MAX && pct(500000) == UINT64_MAX);
	return 0;
}

static int test_add(void)
{
	static const uint64_t first[] = {3, 900, 70000, 5, 12345678};
	static const uint64_t second[] = {2, 900, 1, 66000000, 40};

	memset(&a, 0, sizeof(a));
	memset(&b, 0, sizeof(b));
	memset(&h, 0, sizeof(h));

	for (size_t i = 0; i < sizeof(first) / sizeof(first[0]); i++) {
		bench_hist_record(&a, first[i]);
		bench_hist_record(&h, first[i]);
	}

	for (size_t i = 0; i < sizeof(second) / sizeof(second[0]); i++) {
		bench_hist_record(&b, second[i]);
		bench_hist_record(&h, second[i]);
	}

	CHECK(bench_hist_add(&a, &b) == RR_OK);
	CHECK(memcmp(&a, &h, sizeof(h)) == 0);
	CHECK(a.min == 1 && a.max == 66000000);

	/* An empty histogram changes nothing, and adds to one as a copy. */
	memset(&b, 0, sizeof(b));
	CHECK(bench_hist_add(&a, &b) == RR_OK && memcmp(&a, &h, sizeof(h)) == 0);
	CHECK(bench_hist_add(&b, &h) == RR_OK && memcmp(&b, &h, sizeof(h)) == 0);

	uint32_t i = bench_hist_index(900);

	b.buckets[i] = UINT64_MAX;
	CHECK(bench_hist_add(&a, &b) == RR_ERR_LIMIT && memcmp(&a, &h, sizeof(h)) == 0);
	b.buckets[i] = h.buckets[i];
	b.sum = UINT64_MAX;
	CHECK(bench_hist_add(&a, &b) == RR_ERR_LIMIT && memcmp(&a, &h, sizeof(h)) == 0);
	return 0;
}

/* The number after key in line. False when there is none or it does not fit in 64 bits. */
static bool field_u64(const char *line, const char *key, uint64_t *out)
{
	const char *at = strstr(line, key);

	if (at == NULL) {
		return false;
	}

	char *end = NULL;
	const char *digits = at + strlen(key);

	errno = 0;

	unsigned long long v = strtoull(digits, &end, 10);

	if (errno != 0 || end == digits || *digits < '0' || *digits > '9') {
		return false;
	}

	*out = (uint64_t) v;
	return true;
}

/* The lines of f, parsed. Returns the number of lines, or -1 for one that does not parse. */
static int read_lines(FILE *f, uint64_t t_ms[], uint64_t count[], uint64_t max_us[], int cap)
{
	char line[256];
	int n = 0;

	if (fseek(f, 0, SEEK_SET) != 0) {
		return -1;
	}

	while (fgets(line, sizeof(line), f) != NULL) {
		uint64_t errors = 1;
		uint64_t p50 = 0;
		uint64_t p99 = 0;

		if (n == cap || strstr(line, "{\"t_ms\": ") != line ||
		    !field_u64(line, "{\"t_ms\": ", &t_ms[n]) ||
		    !field_u64(line, ", \"count\": ", &count[n]) ||
		    !field_u64(line, ", \"errors\": ", &errors) ||
		    !field_u64(line, ", \"p50_us\": ", &p50) || !field_u64(line, ", \"p99_us\": ", &p99) ||
		    !field_u64(line, ", \"max_us\": ", &max_us[n]) || errors != 0 || p50 > p99 ||
		    p99 > max_us[n]) {
			return -1;
		}

		n++;
	}

	return n;
}

static int test_interval(void)
{
	static bench_report_t r;
	FILE *f = tmpfile();
	uint64_t t_ms[8];
	uint64_t count[8];
	uint64_t max_us[8];

	CHECK(f != NULL);
	memset(&r, 0, sizeof(r));
	bench_interval_start(&iv, f, 100000, 1000);
	bench_report_latency(&r, &iv, 10);
	bench_report_latency(&r, &iv, 30);
	bench_report_latency(&r, &iv, 20);
	bench_interval_tick(&iv, 100999);
	CHECK(read_lines(f, t_ms, count, max_us, 8) == 0);
	bench_interval_tick(&iv, 101000);
	CHECK(read_lines(f, t_ms, count, max_us, 8) == 1);
	CHECK(t_ms[0] == 100 && count[0] == 3 && max_us[0] == 30);

	/* Two boundaries passed: one line, and the next boundary stays on the 100 ms grid. */
	bench_report_latency(&r, &iv, 7);
	bench_interval_tick(&iv, 350000);
	bench_report_latency(&r, &iv, 8);
	bench_interval_tick(&iv, 400999);
	CHECK(read_lines(f, t_ms, count, max_us, 8) == 2);
	CHECK(t_ms[1] == 349 && count[1] == 1 && max_us[1] == 7);
	bench_interval_tick(&iv, 401000);
	CHECK(read_lines(f, t_ms, count, max_us, 8) == 3);
	CHECK(t_ms[2] == 400 && count[2] == 1 && max_us[2] == 8);

	/* The end prints the rest only. */
	bench_interval_end(&iv, 402000);
	CHECK(read_lines(f, t_ms, count, max_us, 8) == 3);
	bench_report_latency(&r, &iv, 9);
	bench_interval_end(&iv, 403000);
	CHECK(read_lines(f, t_ms, count, max_us, 8) == 4);
	CHECK(t_ms[3] == 402 && count[3] == 1 && max_us[3] == 9);
	CHECK(r.latency.count == 6 && r.latency.max == 30);

	/* No lines without an interval. */
	bench_interval_start(&iv, f, 0, 0);
	bench_report_latency(&r, &iv, 9);
	bench_interval_tick(&iv, UINT64_MAX / 2u);
	bench_interval_end(&iv, UINT64_MAX / 2u);
	CHECK(read_lines(f, t_ms, count, max_us, 8) == 4 && r.latency.count == 7);
	fclose(f);
	return 0;
}

int main(void)
{
	CHECK(test_bounds() == 0);
	CHECK(test_precision() == 0);
	CHECK(test_percentiles() == 0);
	CHECK(test_overflow() == 0);
	CHECK(test_add() == 0);
	CHECK(test_interval() == 0);
	return 0;
}
