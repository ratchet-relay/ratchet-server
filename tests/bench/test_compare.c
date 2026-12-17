/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "cli_common.h"
#include "client_version_string.h"
#include "ratchet/core/log.h"
#include "ratchet/platform/file.h"
#include "rr_bench.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define OLD "test_compare_old.json"
#define NEW "test_compare_new.json"

static char good[BENCH_RECORD_MAX];
static bench_record_t rec;

static void report_fill(bench_report_t *r, uint64_t base)
{
	memset(r, 0, sizeof(*r));
	r->messages = 100;
	r->transactions = 1;
	r->elapsed_us = base + 1u;
	r->user_us = base + 2u;
	r->sys_us = base + 3u;
	r->allocs = base + 4u;
	r->alloc_bytes = base + 5u;
	r->io.read_calls = base + 6u;
	r->io.read_bytes = base + 7u;
	r->io.write_calls = base + 8u;
	r->io.write_bytes = base + 9u;
	r->io.sync_calls = UINT64_MAX;
	r->repl.frames = base + 10u;
	r->repl.frame_bytes = base + 11u;
	r->repl.fragments = base + 12u;
	r->repl.queue_peak = base + 13u;
	r->repl.bench_cpu_us = base + 1u;
	r->repl.commits = 1;
	r->repl.commit_total_us = base + 14u;
	r->repl.commit_max_us = base + 15u;
	r->repl.threads_max = base + 16u;
	r->repl.ctx_voluntary = base + 17u;
	r->repl.ctx_involuntary = base + 18u;

	/* Bucket bounds, so the record shows the values themselves. */
	bench_hist_record(&r->latency, base + 20u);
	bench_hist_record(&r->latency, base + 296u);
	bench_hist_record(&r->latency, 4980736u);
}

static rr_status_t write_record(const char *path, const char *arg, const bench_report_t *r)
{
	char cmd[] = "commit";
	char a0[64];
	char a1[] = "q\"uo\\te\x1f";
	char *argv[] = {a0, a1};
	bench_budget_t b[2];

	snprintf(a0, sizeof(a0), "%s", arg);

	if (bench_budget_parse("allocs-per-msg=0.5", &b[0]) != RR_OK ||
	    bench_budget_parse("syncs-per-msg=0", &b[1]) != RR_OK) {
		return RR_ERR_INVALID;
	}

	bench_run_t run = {
	    .command = cmd, .argc = 2, .argv = argv, .durable = true, .budgets = b, .budget_count = 2};

	return bench_record_write(path, &run, r);
}

static int write_text(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");

	if (f == NULL) {
		return -1;
	}

	size_t n = fwrite(text, 1, strlen(text), f);

	return fclose(f) == 0 && n == strlen(text) ? 0 : -1;
}

static int read_text(const char *path, char *out, size_t cap)
{
	FILE *f = fopen(path, "r");

	if (f == NULL) {
		return -1;
	}

	size_t n = fread(out, 1, cap - 1u, f);

	out[n] = '\0';
	fclose(f);
	return 0;
}

/* The good record with the first `from` replaced by `to`, loaded. */
static rr_status_t load_edit(const char *from, const char *to)
{
	static char text[BENCH_RECORD_MAX * 2u];
	const char *at = strstr(good, from);

	if (at == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	size_t head = (size_t) (at - good);

	snprintf(text, sizeof(text), "%.*s%s%s", (int) head, good, to, at + strlen(from));

	if (write_text(OLD, text) != 0) {
		return RR_ERR_IO;
	}

	return bench_record_load(OLD, &rec);
}

static int test_round_trip(void)
{
	bench_report_t r;

	report_fill(&r, 1000);
	CHECK(write_record(OLD, "--dir=x", &r) == RR_OK);
	CHECK(read_text(OLD, good, sizeof(good)) == 0);
	CHECK(bench_record_load(OLD, &rec) == RR_OK);
	CHECK(memcmp(&rec.report, &r, sizeof(r)) == 0);
	CHECK(strcmp(rec.command, "commit") == 0);
	CHECK(strcmp(rec.args, "--dir=x q\"uo\\te\x1f") == 0);
	CHECK(rec.durable && rec.merged == 1 && rec.report.latency.count == 3);
	CHECK(rec.platform[0] != '\0' && rec.machine[0] != '\0');
	CHECK(strcmp(rec.tool, "rr_bench " RRC_BUILD_VERSION_STRING) == 0);
	return 0;
}

/* Every bucket holds a 16-digit count and the args are as long as they may be: it still fits. */
static int test_largest(void)
{
	static bench_report_t r;
	static char arg[BENCH_ARGS_MAX + 1u];
	char cmd[] = "commit";
	char *argv[] = {arg};

	memset(&r, 0, sizeof(r));
	memset(arg, 'a', sizeof(arg) - 1u);
	arg[sizeof(arg) - 1u] = '\0';

	for (uint32_t i = 0; i < BENCH_HIST_BUCKETS; i++) {
		r.latency.buckets[i] = UINT64_C(7000000000000000);
	}

	r.latency.count = UINT64_C(7000000000000000) * BENCH_HIST_BUCKETS;
	r.latency.max = BENCH_HIST_TOP - 1u;
	r.latency.sum = UINT64_MAX;
	r.messages = UINT64_MAX;

	bench_run_t run = {.command = cmd, .argc = 1, .argv = argv, .durable = true};

	/* The args need room for their end. */
	CHECK(bench_record_write(OLD, &run, &r) == RR_ERR_INVALID);
	arg[sizeof(arg) - 2u] = '\0';
	CHECK(bench_record_write(OLD, &run, &r) == RR_OK);
	CHECK(bench_record_load(OLD, &rec) == RR_OK);
	CHECK(memcmp(&rec.report, &r, sizeof(r)) == 0 && rec.merged == 1);
	CHECK(strlen(rec.args) == BENCH_ARGS_MAX - 1u);
	return 0;
}

static int test_refused(void)
{
	static char big[BENCH_RECORD_MAX + 2u];

	CHECK(load_edit("\"syncs\": 18446744073709551615", "\"syncs\": 18446744073709551616") ==
	      RR_ERR_CORRUPT);
	CHECK(load_edit("\"syncs\": 18446744073709551615", "\"syncs\": 01") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"syncs\": 18446744073709551615", "\"syncs\": -1") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"syncs\": 18446744073709551615", "\"syncs\": 1.5") == RR_ERR_CORRUPT);
	CHECK(load_edit("{\"format\": 1,", "{\"format\": 2, \"new\": 1,") == RR_ERR_CORRUPT);
	CHECK(load_edit("{\"format\": 1,", "{\"format\": 0,") == RR_ERR_CORRUPT);
	CHECK(load_edit("{\"format\": 1,", "{ \"format\": 2,") == RR_ERR_CORRUPT);
	CHECK(load_edit("{\"format\": 1,", "{ \"format\": 1,") == RR_OK);
	CHECK(load_edit("\"threads_max\"", "\"threads\"") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"fragments\": 1012, ", "") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"git_dirty\"", "\"extra\": 1, \"git_dirty\"") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"durable\"", "\"sanitizers\": true, \"durable\"") == RR_ERR_CORRUPT);
	CHECK(load_edit(", \"build\": ", ", \"x\": ") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"transactions\": 1, ", "") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"elapsed\": 1001", "\"elapsed\": {\"elapsed\": 1}") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"durable\": true", "\"durable\": 1") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"command\": \"commit\"", "\"command\": \"a\\nb\"") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"command\": \"commit\"", "\"command\": \"a\\u0000b\"") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"command\": \"commit\"", "\"command\": \"a\\u0041\"") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"command\": \"commit\"", "\"command\": \"a\tb\"") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"command\": \"commit\"",
	                "\"command\": \"01234567890123456789012345678901\"") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"command\": \"commit\"",
	                "\"command\": \"0123456789012345678901234567890\"") == RR_OK);
	CHECK(load_edit("\"command\": \"commit\"", "\"command\": \"\\u001F\"") == RR_OK);
	CHECK(load_edit("}\n", "}\n{}") == RR_ERR_CORRUPT);
	CHECK(load_edit("}\n", "") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"budgets\": [", "\"budgets\": [{}, ") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"budgets\": [", "\"budgets\": {") == RR_ERR_CORRUPT);

	/* A record of before the latency histogram. */
	CHECK(load_edit(", \"merged\": 1", "") == RR_ERR_CORRUPT);
	CHECK(load_edit(", \"merged\": 1", ", \"merged\": 0") == RR_ERR_CORRUPT);
	CHECK(load_edit(", \"merged\": 1", ", \"merged\": 7") == RR_OK && rec.merged == 7);
	CHECK(load_edit("\"latency_us\"", "\"latency\"") == RR_ERR_CORRUPT);

	/* The good buckets are [1020, 1], [1296, 1], [4980736, 1]. */
	CHECK(load_edit("[1020, 1]", "[1021, 1]") == RR_ERR_CORRUPT);
	CHECK(load_edit("[1020, 1], [1296, 1]", "[1296, 1], [1020, 1]") == RR_ERR_CORRUPT);
	CHECK(load_edit("[1020, 1], [1296, 1]", "[1020, 1], [1020, 1]") == RR_ERR_CORRUPT);
	CHECK(load_edit("[1296, 1]", "[1296, 0]") == RR_ERR_CORRUPT);

	/* Counts that still add up: only the order and the count-0 rules refuse these. */
	CHECK(load_edit("[[1020, 1]", "[[1020, 5], [1020, 1]") == RR_ERR_CORRUPT);
	CHECK(load_edit("[1020, 1], [1296, 1]", "[1020, 1], [1104, 0], [1296, 1]") == RR_ERR_CORRUPT);
	CHECK(load_edit("[1020, 1], [1296, 1]", "[1020, 1], [1104, 0]") == RR_ERR_CORRUPT);
	CHECK(load_edit("[4980736, 1]", "[67108864, 1]") == RR_ERR_CORRUPT);
	CHECK(load_edit("[4980736, 1]", "[4980736, 1, 2]") == RR_ERR_CORRUPT);
	CHECK(load_edit("[1296, 1]", "[1296, 2]") == RR_ERR_CORRUPT);
	CHECK(load_edit("{\"count\": 3,", "{\"count\": 4,") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"overflow\": 0", "\"overflow\": 1") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"min\": 1020", "\"min\": 1024") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"min\": 1020", "\"min\": 1023") == RR_OK);
	CHECK(load_edit("\"max\": 4980736", "\"max\": 4980735") == RR_ERR_CORRUPT);
	CHECK(load_edit("\"max\": 4980736", "\"max\": 5013503") == RR_OK);
	CHECK(load_edit("\"max\": 4980736", "\"max\": 5013504") == RR_ERR_CORRUPT);

	/* An overflow: the max lies above the buckets. */
	CHECK(load_edit("{\"count\": 3, \"min\": 1020, \"max\": 4980736",
	                "{\"count\": 4, \"min\": 1020, \"max\": 67108864") == RR_ERR_CORRUPT);
	CHECK(load_edit("{\"count\": 3, \"min\": 1020, \"max\": 4980736, \"sum\": 4983052, "
	                "\"overflow\": 0",
	                "{\"count\": 4, \"min\": 1020, \"max\": 67108864, \"sum\": 4983052, "
	                "\"overflow\": 1") == RR_OK);
	CHECK(rec.report.latency.overflow == 1 && rec.report.latency.count == 4);
	CHECK(load_edit("{\"count\": 3, \"min\": 1020, \"max\": 4980736, \"sum\": 4983052, "
	                "\"overflow\": 0",
	                "{\"count\": 4, \"min\": 1020, \"max\": 67108863, \"sum\": 4983052, "
	                "\"overflow\": 1") == RR_ERR_CORRUPT);

	/* No value. */
	const char *full = "{\"count\": 3, \"min\": 1020, \"max\": 4980736, \"sum\": 4983052, "
	                   "\"overflow\": 0,\n  \"buckets\": [[1020, 1], [1296, 1], [4980736, 1]]}";

	CHECK(load_edit(full, "{\"count\": 0, \"min\": 0, \"max\": 0, \"sum\": 0, \"overflow\": 0, "
	                      "\"buckets\": []}") == RR_OK);
	CHECK(load_edit(full, "{\"count\": 0, \"min\": 0, \"max\": 0, \"sum\": 5, \"overflow\": 0, "
	                      "\"buckets\": []}") == RR_ERR_CORRUPT);
	CHECK(load_edit(full, "{\"count\": 1, \"min\": 0, \"max\": 0, \"sum\": 0, \"overflow\": 0, "
	                      "\"buckets\": []}") == RR_ERR_CORRUPT);

	/* The good record has 2 budgets: 14 more is the most, 15 more is one too many. */
	char more[2048] = "\"budgets\": [";

	for (int i = 0; i < 15; i++) {
		strcat(more, "{\"key\": \"k\", \"limit\": \"1\", \"count\": 0, \"pass\": true}, ");

		if (i == 13) {
			CHECK(load_edit("\"budgets\": [", more) == RR_OK);
		}
	}

	CHECK(load_edit("\"budgets\": [", more) == RR_ERR_CORRUPT);

	/* "}" and spaces in place of "}\n" make a file of exactly BENCH_RECORD_MAX bytes. */
	size_t pad = BENCH_RECORD_MAX - (strlen(good) - 1u);

	big[0] = '}';
	memset(big + 1, ' ', pad);
	big[1u + pad] = '\0';
	CHECK(load_edit("}\n", big) == RR_OK);
	big[1u + pad] = ' ';
	big[2u + pad] = '\0';
	CHECK(load_edit("}\n", big) == RR_ERR_LIMIT);
	CHECK(bench_record_load("test_compare_missing.json", &rec) == RR_ERR_NOT_FOUND);
	return 0;
}

static int regressed(uint64_t old_v, uint64_t old_n, uint64_t new_v, uint64_t new_n,
                     const char *pct)
{
	bench_threshold_t t;
	bool out = false;

	if (bench_threshold_parse(pct, &t) != RR_OK) {
		return -1;
	}

	rr_status_t st = bench_compare_regressed(old_v, old_n, new_v, new_n, &t, &out);

	return st == RR_ERR_LIMIT ? 2 : st != RR_OK ? -1 : out ? 1 : 0;
}

static int test_threshold(void)
{
	bench_threshold_t t;

	CHECK(bench_threshold_parse("5", &t) == RR_OK && t.num == 5 && t.scale == 1);
	CHECK(bench_threshold_parse("0.25", &t) == RR_OK && t.num == 25 && t.scale == 100);
	CHECK(bench_threshold_parse("0.125", &t) == RR_ERR_INVALID);
	CHECK(bench_threshold_parse("", &t) == RR_ERR_INVALID);
	CHECK(bench_threshold_parse("-1", &t) == RR_ERR_INVALID);
	CHECK(bench_threshold_parse("5%", &t) == RR_ERR_INVALID);

	CHECK(regressed(7, 3, 7, 3, "0") == 0);
	CHECK(regressed(7, 3, 8, 3, "0") == 1);
	CHECK(regressed(7, 3, 6, 3, "0") == 0);
	CHECK(regressed(0, 10, 0, 20, "0") == 0);
	CHECK(regressed(0, 10, 1, 20, "1000") == 1);
	CHECK(regressed(100, 100, 105, 100, "5") == 0);
	CHECK(regressed(100, 100, 106, 100, "5") == 1);
	CHECK(regressed(100, 100, 210, 200, "5") == 0);
	CHECK(regressed(100, 100, 211, 200, "5") == 1);
	CHECK(regressed(10000, 1, 10001, 1, "0.01") == 0);
	CHECK(regressed(10000, 1, 10002, 1, "0.01") == 1);
	CHECK(regressed(UINT64_MAX / 100u, 1, UINT64_MAX / 100u, 1, "0") == 0);
	CHECK(regressed(UINT64_MAX / 100u + 1u, 1, 0, 1, "0") == 2);
	CHECK(regressed(1, UINT64_MAX / 100u + 1u, 0, 1, "0") == 2);
	CHECK(regressed(1, 1, 0, 1, "18446744073709551516") == 2);
	return 0;
}

static int test_metric(void)
{
	bool sel[BENCH_METRIC_COUNT];

	CHECK(bench_metric_parse("allocs,sys", sel) == RR_OK);
	CHECK(sel[BENCH_BUDGET_ALLOCS] && sel[BENCH_METRIC_SYS] && !sel[BENCH_METRIC_USER]);
	CHECK(bench_metric_parse("write-bytes", sel) == RR_OK && sel[BENCH_BUDGET_WRITE_BYTES]);
	CHECK(bench_metric_parse("allocs,allocs", sel) == RR_ERR_INVALID);
	CHECK(bench_metric_parse("", sel) == RR_ERR_INVALID);
	CHECK(bench_metric_parse("allocs,", sel) == RR_ERR_INVALID);
	CHECK(bench_metric_parse("alloc", sel) == RR_ERR_INVALID);
	CHECK(bench_metric_parse("allocsx", sel) == RR_ERR_INVALID);

	bench_report_t r;

	report_fill(&r, 0);

	for (int m = 0; m < BENCH_METRIC_COUNT; m++) {
		CHECK(bench_metric_parse(bench_metric_name(m), sel) == RR_OK && sel[m]);
		CHECK(m == BENCH_BUDGET_SYNCS ? bench_metric_value(&r, m) == UINT64_MAX
		                              : bench_metric_value(&r, m) != 0);
	}

	CHECK(bench_metric_value(&r, BENCH_METRIC_P50) == 296);
	CHECK(bench_metric_value(&r, BENCH_METRIC_P99) == 4980736);
	CHECK(bench_metric_value(&r, BENCH_METRIC_P999) == 4980736);
	CHECK(bench_metric_value(&r, BENCH_METRIC_LATENCY_MAX) == 4980736);
	CHECK(bench_metric_per_run(BENCH_METRIC_P50) && bench_metric_per_run(BENCH_METRIC_LATENCY_MAX));
	CHECK(!bench_metric_per_run(BENCH_METRIC_FRAMES));

	return 0;
}

static int test_check(void)
{
	static bench_record_t a;
	static bench_record_t b;
	FILE *err = fopen("/dev/null", "w");

	CHECK(err != NULL);
	memset(&a, 0, sizeof(a));
	strcpy(a.platform, "Linux");
	strcpy(a.machine, "x86_64");
	strcpy(a.command, "commit");
	a.report.messages = 1;
	b = a;
	strcpy(b.args, "--count=2");
	CHECK(bench_compare_check(&a, &b, err) == RR_OK);
	strcpy(b.platform, "Darwin");
	CHECK(bench_compare_check(&a, &b, err) == RR_ERR_INVALID);
	b = a;
	strcpy(b.machine, "arm64");
	CHECK(bench_compare_check(&a, &b, err) == RR_ERR_INVALID);
	b = a;
	strcpy(b.command, "apply");
	CHECK(bench_compare_check(&a, &b, err) == RR_ERR_INVALID);
	b = a;
	b.report.messages = 0;
	CHECK(bench_compare_check(&a, &b, err) == RR_ERR_INVALID);
	CHECK(bench_compare_check(&b, &a, err) == RR_ERR_INVALID);
	fclose(err);
	return 0;
}

/* True when bench_compare_check warns that the runs of these two tool texts differ in tool. */
static int warns_tool(const char *old_tool, const char *new_tool)
{
	static bench_record_t a;
	static bench_record_t b;
	char out[512];
	FILE *err = tmpfile();

	if (err == NULL) {
		return -1;
	}

	memset(&a, 0, sizeof(a));
	strcpy(a.platform, "Linux");
	strcpy(a.machine, "x86_64");
	strcpy(a.command, "commit");
	a.report.messages = 1;
	b = a;
	snprintf(a.tool, sizeof(a.tool), "%s", old_tool);
	snprintf(b.tool, sizeof(b.tool), "%s", new_tool);

	rr_status_t st = bench_compare_check(&a, &b, err);
	size_t n = 0;

	if (st == RR_OK && fseek(err, 0, SEEK_SET) == 0) {
		n = fread(out, 1, sizeof(out) - 1u, err);
	}

	fclose(err);

	if (st != RR_OK) {
		return -1;
	}

	out[n] = '\0';
	return strstr(out, "differ in tool") != NULL;
}

static int test_tool(void)
{
	CHECK(warns_tool("rr_bench 0.1-dev+2881369abcde", "rr_bench 0.1-dev+394e970639e2") == 0);
	CHECK(warns_tool("rr_bench 0.1-dev", "rr_bench 0.1-dev+394e970639e2") == 0);
	CHECK(warns_tool("rr_bench 0.1.1", "rr_bench 0.1.1") == 0);
	CHECK(warns_tool("rr_bench 0.1.1", "rr_bench 0.1-dev+394e970639e2") == 1);
	CHECK(warns_tool("rr_bench 0.1.0-dev+2881369abcde", "rr_bench 0.1-dev+2881369abcde") == 1);
	CHECK(warns_tool("rr_bench 0.1", "rr_bench 0.1.0") == 1);
	return 0;
}

static int compare(char *a1, char *a2, char *a3, char *a4)
{
	char *argv[] = {"compare", a1, a2, a3, a4, NULL};
	int argc = 1;

	while (argc < 5 && argv[argc] != NULL) {
		argc++;
	}

	optind = 1;
	return bench_compare(argc, argv);
}

static int test_cli(void)
{
	static char text[BENCH_RECORD_MAX * 2u];
	static bench_report_t r;

	report_fill(&r, 1000);
	r.io.sync_calls = 0;
	CHECK(write_record(OLD, "--dir=x", &r) == RR_OK);
	r.allocs++;
	CHECK(write_record(NEW, "--dir=y", &r) == RR_OK);

	CHECK(compare(OLD, NEW, NULL, NULL) == CLI_EXIT_OK);
	CHECK(compare("--threshold=0", OLD, NEW, NULL) == CLI_EXIT_DEGRADED);
	CHECK(compare("--threshold=0", NEW, OLD, NULL) == CLI_EXIT_OK);
	CHECK(compare("--threshold=0", "--metric=syncs,elapsed", OLD, NEW) == CLI_EXIT_OK);
	CHECK(compare("--threshold=0.1", OLD, NEW, NULL) == CLI_EXIT_OK);
	CHECK(compare(OLD, NULL, NULL, NULL) == CLI_EXIT_USAGE);
	CHECK(compare(OLD, NEW, NEW, NULL) == CLI_EXIT_USAGE);
	CHECK(compare("--threshold=x", OLD, NEW, NULL) == CLI_EXIT_USAGE);
	CHECK(compare("--metric=bogus", OLD, NEW, NULL) == CLI_EXIT_USAGE);
	CHECK(compare("--threshold", "0", OLD, NEW) == CLI_EXIT_DEGRADED);
	CHECK(compare("--threshold", "-1", OLD, NEW) == CLI_EXIT_USAGE);
	CHECK(compare(OLD, "test_compare_missing.json", NULL, NULL) == CLI_EXIT_FAIL);

	/* Half the messages and the same peak and commit times: a value per run is not divided. */
	report_fill(&r, 1000);
	CHECK(write_record(OLD, "--dir=x", &r) == RR_OK);
	r.messages /= 2u;
	CHECK(write_record(NEW, "--dir=x", &r) == RR_OK);
	CHECK(compare("--threshold=0", "--metric=queue-peak,commit-mean,commit-max", OLD, NEW) ==
	      CLI_EXIT_OK);
	CHECK(compare("--threshold=0", "--metric=frames", OLD, NEW) == CLI_EXIT_DEGRADED);
	CHECK(compare("--threshold=0", "--metric=p50,p99,p999,latency-max", OLD, NEW) == CLI_EXIT_OK);
	bench_hist_record(&r.latency, 4980736u);
	bench_hist_record(&r.latency, 4980736u);
	CHECK(write_record(NEW, "--dir=x", &r) == RR_OK);
	CHECK(compare("--threshold=0", "--metric=p50", OLD, NEW) == CLI_EXIT_DEGRADED);
	CHECK(compare("--threshold=0", "--metric=p99,p999,latency-max", OLD, NEW) == CLI_EXIT_OK);

	CHECK(read_text(NEW, text, sizeof(text)) == 0);

	char *at = strstr(text, "\"platform\": \"");

	CHECK(at != NULL);
	at[13] = at[13] == 'Z' ? 'Y' : 'Z';
	CHECK(write_text(NEW, text) == 0);
	CHECK(compare(OLD, NEW, NULL, NULL) == CLI_EXIT_FAIL);
	return 0;
}

int main(void)
{
	rr_log_set_level(RR_LOG_ERROR);
	CHECK(test_round_trip() == 0);
	CHECK(test_refused() == 0);
	CHECK(test_largest() == 0);
	CHECK(test_threshold() == 0);
	CHECK(test_metric() == 0);
	CHECK(test_check() == 0);
	CHECK(test_tool() == 0);
	CHECK(test_cli() == 0);
	rr_file_unlink(OLD);
	rr_file_unlink(NEW);
	return 0;
}
