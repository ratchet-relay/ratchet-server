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

#define REC_A "test_merge_a.json"
#define REC_B "test_merge_b.json"
#define REC_OUT "test_merge_out.json"
#define REC_TWICE "test_merge_twice.json"

static bench_record_t a;
static bench_record_t b;
static bench_record_t out;
static bench_report_t r;

static rr_status_t write_run(const char *path, const char *command, uint64_t base)
{
	char a0[] = "--count=10";
	char *argv[] = {a0};

	memset(&r, 0, sizeof(r));
	r.messages = base;
	r.transactions = base / 10u;
	r.elapsed_us = 1000u + base;
	r.user_us = 100u + base;
	r.sys_us = 10u + base;
	r.allocs = 1u + base;
	r.alloc_bytes = 2u + base;
	r.io.read_calls = 3u + base;
	r.io.read_bytes = 4u + base;
	r.io.write_calls = 5u + base;
	r.io.write_bytes = 6u + base;
	r.io.sync_calls = 7u + base;
	bench_hist_record(&r.latency, base);
	bench_hist_record(&r.latency, 5u * base);

	bench_run_t run = {.command = command, .argc = 1, .argv = argv, .durable = true};

	return bench_record_write(path, &run, &r);
}

static int merge(int argc, char **argv)
{
	optind = 1;
	return bench_merge(argc, argv);
}

/* a is as out: the report and the number of runs. */
static bool unchanged(void)
{
	return memcmp(&a.report, &out.report, sizeof(a.report)) == 0 && a.merged == out.merged;
}

static int test_add(void)
{
	CHECK(write_run(REC_A, "commit", 100) == RR_OK && write_run(REC_B, "commit", 300) == RR_OK);
	CHECK(bench_record_load(REC_A, &a) == RR_OK && bench_record_load(REC_B, &b) == RR_OK);
	CHECK(bench_merge_check(&a, &a, stderr) == RR_OK && bench_merge_check(&a, &b, stderr) == RR_OK);
	CHECK(bench_merge_add(&a, &b) == RR_OK);

	const bench_report_t *m = &a.report;

	CHECK(a.merged == 2 && m->messages == 400 && m->transactions == 40);
	CHECK(m->elapsed_us == 1300 && m->user_us == 600 && m->sys_us == 420);
	CHECK(m->allocs == 402 && m->alloc_bytes == 404 && m->io.read_calls == 406);
	CHECK(m->io.read_bytes == 408 && m->io.write_calls == 410 && m->io.write_bytes == 412);
	CHECK(m->io.sync_calls == 414);
	CHECK(m->latency.count == 4 && m->latency.min == 100 && m->latency.max == 1500);
	CHECK(m->latency.sum == 2400 && bench_hist_percentile(&m->latency, 500000u) == 300);

	/* The longer run need not be the later one. */
	CHECK(bench_record_load(REC_A, &out) == RR_OK && bench_merge_add(&b, &out) == RR_OK);
	CHECK(b.report.elapsed_us == 1300 && b.merged == 2);

	/* A sum that passes 64 bits changes nothing. */
	CHECK(bench_record_load(REC_A, &a) == RR_OK);
	out = a;
	b.report.io.sync_calls = UINT64_MAX;
	CHECK(bench_merge_add(&a, &b) == RR_ERR_LIMIT && unchanged());
	b.report.io.sync_calls = 0;
	b.report.latency.sum = UINT64_MAX;
	CHECK(bench_merge_add(&a, &b) == RR_ERR_LIMIT && unchanged());
	b.report.latency.sum = 0;
	b.merged = UINT64_MAX;
	CHECK(bench_merge_add(&a, &b) == RR_ERR_LIMIT && unchanged());
	return 0;
}

static int refused(void (*change)(bench_record_t *))
{
	FILE *err = fopen("/dev/null", "w");

	if (err == NULL) {
		return 0;
	}

	b = a;
	change(&b);

	rr_status_t st = bench_merge_check(&a, &b, err);

	fclose(err);
	return st == RR_ERR_INVALID;
}

static void other_command(bench_record_t *x)
{
	strcpy(x->command, "apply");
}

static void other_git(bench_record_t *x)
{
	strcpy(x->git, "0000000");
}

static void other_dirty(bench_record_t *x)
{
	x->git_dirty = !x->git_dirty;
}

static void other_build(bench_record_t *x)
{
	strcpy(x->build, "Other");
}

static void other_compiler(bench_record_t *x)
{
	strcpy(x->compiler, "Other 1.0");
}

static void other_sanitizers(bench_record_t *x)
{
	x->sanitizers = !x->sanitizers;
}

static void other_durable(bench_record_t *x)
{
	x->durable = !x->durable;
}

static void other_platform(bench_record_t *x)
{
	strcpy(x->platform, "Other");
}

static void other_machine(bench_record_t *x)
{
	strcpy(x->machine, "other64");
}

static void replicate_run(bench_record_t *x)
{
	strcpy(x->command, "replicate");
}

static void overflow(bench_record_t *x)
{
	bench_hist_record(&x->report.latency, BENCH_HIST_TOP);
}

static void other_release(bench_record_t *x)
{
	strcpy(x->release, "0.0.0");
}

static int test_check(void)
{
	CHECK(bench_record_load(REC_A, &a) == RR_OK);
	CHECK(refused(other_command) && refused(other_git) && refused(other_dirty));
	CHECK(refused(other_build) && refused(other_compiler) && refused(other_sanitizers));
	CHECK(refused(other_durable) && refused(other_platform) && refused(other_machine));
	CHECK(refused(overflow));

	/* Hosts of one machine type may run other kernels. */
	CHECK(!refused(other_release));

	/* A replicate run is refused even with itself. */
	FILE *err = fopen("/dev/null", "w");

	CHECK(err != NULL);
	replicate_run(&a);
	b = a;
	CHECK(bench_merge_check(&a, &b, err) == RR_ERR_INVALID);
	fclose(err);
	return 0;
}

static int test_cli(void)
{
	static char *many[BENCH_MERGE_MAX + 5u];
	char *two[] = {"merge", "-o", REC_OUT, REC_A, REC_B, NULL};
	char *one[] = {"merge", REC_A, NULL};
	char *missing[] = {"merge", REC_A, "test_merge_missing.json", NULL};
	char *other[] = {"merge", REC_A, REC_TWICE, NULL};

	CHECK(write_run(REC_A, "commit", 100) == RR_OK && write_run(REC_B, "commit", 300) == RR_OK);
	CHECK(merge(5, two) == CLI_EXIT_OK);
	CHECK(bench_record_load(REC_OUT, &out) == RR_OK && out.merged == 2);
	CHECK(out.report.messages == 400 && out.report.elapsed_us == 1300);
	CHECK(strcmp(out.args, "--count=10") == 0 && strcmp(out.command, "commit") == 0);

	/* compare reads a merged record, and a merged record merges again. */
	char *cmp[] = {"compare", REC_OUT, REC_OUT, NULL};

	optind = 1;
	CHECK(bench_compare(3, cmp) == CLI_EXIT_OK);

	char *again[] = {"merge", "-o", REC_TWICE, REC_OUT, REC_A, NULL};

	CHECK(merge(5, again) == CLI_EXIT_OK);
	CHECK(bench_record_load(REC_TWICE, &out) == RR_OK && out.merged == 3);
	CHECK(out.report.messages == 500);

	CHECK(merge(2, one) == CLI_EXIT_USAGE);
	CHECK(merge(3, missing) == CLI_EXIT_FAIL);

	/* 2 to 64 records. */
	many[0] = "merge";
	many[1] = "-o";
	many[2] = REC_OUT;

	for (unsigned i = 0; i <= BENCH_MERGE_MAX; i++) {
		many[3u + i] = REC_A;
	}

	CHECK(merge(3 + (int) BENCH_MERGE_MAX, many) == CLI_EXIT_OK);
	CHECK(bench_record_load(REC_OUT, &out) == RR_OK && out.merged == BENCH_MERGE_MAX);
	CHECK(out.report.messages == 100u * BENCH_MERGE_MAX && out.report.elapsed_us == 1100);
	CHECK(merge(4 + (int) BENCH_MERGE_MAX, many) == CLI_EXIT_USAGE);

	CHECK(write_run(REC_TWICE, "apply", 100) == RR_OK);
	CHECK(merge(3, other) == CLI_EXIT_FAIL);
	CHECK(write_run(REC_TWICE, "replicate", 100) == RR_OK);
	CHECK(merge(3, other) == CLI_EXIT_FAIL);
	return 0;
}

int main(void)
{
	rr_log_set_level(RR_LOG_ERROR);
	CHECK(test_add() == 0);
	CHECK(test_check() == 0);
	CHECK(test_cli() == 0);
	rr_file_unlink(REC_A);
	rr_file_unlink(REC_B);
	rr_file_unlink(REC_OUT);
	rr_file_unlink(REC_TWICE);
	return 0;
}
