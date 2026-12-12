/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "cli_common.h"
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
	CHECK(rec.durable);
	CHECK(rec.platform[0] != '\0' && rec.machine[0] != '\0');
	return 0;
}

static int test_refused(void)
{
	char big[BENCH_RECORD_MAX + 2u];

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
	bench_report_t r;
	char text[BENCH_RECORD_MAX * 2u];

	report_fill(&r, 1000);
	r.io.sync_calls = 0;
	CHECK(write_record(OLD, "--dir=x", &r) == RR_OK);
	r.allocs++;
	CHECK(write_record(NEW, "--dir=y", &r) == RR_OK);

	CHECK(compare(OLD, NEW, NULL, NULL) == CLI_EXIT_OK);
	CHECK(compare("--threshold=0", OLD, NEW, NULL) == BENCH_EXIT_BUDGET);
	CHECK(compare("--threshold=0", NEW, OLD, NULL) == CLI_EXIT_OK);
	CHECK(compare("--threshold=0", "--metric=syncs,elapsed", OLD, NEW) == CLI_EXIT_OK);
	CHECK(compare("--threshold=0.1", OLD, NEW, NULL) == CLI_EXIT_OK);
	CHECK(compare(OLD, NULL, NULL, NULL) == CLI_EXIT_USAGE);
	CHECK(compare(OLD, NEW, NEW, NULL) == CLI_EXIT_USAGE);
	CHECK(compare("--threshold=x", OLD, NEW, NULL) == CLI_EXIT_USAGE);
	CHECK(compare("--metric=bogus", OLD, NEW, NULL) == CLI_EXIT_USAGE);
	CHECK(compare("--threshold", "0", OLD, NEW) == CLI_EXIT_USAGE);
	CHECK(compare(OLD, "test_compare_missing.json", NULL, NULL) == CLI_EXIT_FAIL);

	/* Half the messages and the same peak and commit times: a value per run is not divided. */
	report_fill(&r, 1000);
	CHECK(write_record(OLD, "--dir=x", &r) == RR_OK);
	r.messages /= 2u;
	CHECK(write_record(NEW, "--dir=x", &r) == RR_OK);
	CHECK(compare("--threshold=0", "--metric=queue-peak,commit-mean,commit-max", OLD, NEW) ==
	      CLI_EXIT_OK);
	CHECK(compare("--threshold=0", "--metric=frames", OLD, NEW) == BENCH_EXIT_BUDGET);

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
	CHECK(test_threshold() == 0);
	CHECK(test_metric() == 0);
	CHECK(test_check() == 0);
	CHECK(test_cli() == 0);
	rr_file_unlink(OLD);
	rr_file_unlink(NEW);
	return 0;
}
