/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "cli_common.h"
#include "ratchet/core/log.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "rr_bench.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define WORK "test_budget.work"
#define RECORD "test_budget.json"

static int pass(const char *arg, uint64_t count, uint64_t messages)
{
	bench_budget_t b;
	bench_report_t r;

	memset(&r, 0, sizeof(r));
	r.messages = messages;
	r.allocs = count;

	if (bench_budget_parse(arg, &b) != RR_OK || b.key != BENCH_BUDGET_ALLOCS) {
		return -1;
	}

	return bench_budget_pass(&b, &r) ? 1 : 0;
}

static int test_parse(void)
{
	bench_budget_t b;

	CHECK(bench_budget_parse("syncs-per-msg=0", &b) == RR_OK && b.key == BENCH_BUDGET_SYNCS);
	CHECK(b.num == 0 && b.scale == 1 && strcmp(b.text, "0") == 0);
	CHECK(bench_budget_parse("write-bytes-per-msg=12.250", &b) == RR_OK);
	CHECK(b.key == BENCH_BUDGET_WRITE_BYTES && b.num == 12250 && b.scale == 1000);
	CHECK(bench_budget_parse("alloc-bytes-per-msg=0.000001", &b) == RR_OK && b.scale == 1000000);
	CHECK(bench_budget_parse("allocs-per-msg=0.0000001", &b) == RR_ERR_INVALID);
	CHECK(bench_budget_parse("allocs-per-msg=", &b) == RR_ERR_INVALID);
	CHECK(bench_budget_parse("allocs-per-msg=1.", &b) == RR_ERR_INVALID);
	CHECK(bench_budget_parse("allocs-per-msg=.5", &b) == RR_OK && b.num == 5 && b.scale == 10);
	CHECK(bench_budget_parse("allocs-per-msg=1.2.3", &b) == RR_ERR_INVALID);
	CHECK(bench_budget_parse("allocs-per-msg=-1", &b) == RR_ERR_INVALID);
	CHECK(bench_budget_parse("allocs-per-msg=99999999999999999999", &b) == RR_ERR_INVALID);
	CHECK(bench_budget_parse("allocs=1", &b) == RR_ERR_INVALID);
	CHECK(bench_budget_parse("allocs-per-msg", &b) == RR_ERR_INVALID);
	CHECK(bench_budget_parse("elapsed-per-msg=1", &b) == RR_ERR_INVALID);
	return 0;
}

static int test_compare(void)
{
	CHECK(pass("allocs-per-msg=0", 0, 10) == 1);
	CHECK(pass("allocs-per-msg=0", 1, 10) == 0);
	CHECK(pass("allocs-per-msg=0.1", 1, 10) == 1);
	CHECK(pass("allocs-per-msg=0.099999", 1, 10) == 0);
	CHECK(pass("allocs-per-msg=0.333333", 1, 3) == 0);
	CHECK(pass("allocs-per-msg=0.333334", 1, 3) == 1);
	CHECK(pass("allocs-per-msg=0.5", 2, 4) == 1);
	CHECK(pass("allocs-per-msg=0.499999", 2, 4) == 0);
	CHECK(pass("allocs-per-msg=2", 7, 3) == 0);
	CHECK(pass("allocs-per-msg=2.333334", 7, 3) == 1);
	CHECK(pass("allocs-per-msg=2.333333", 7, 3) == 0);
	CHECK(pass("allocs-per-msg=1", UINT64_MAX, UINT64_MAX) == 1);
	CHECK(pass("allocs-per-msg=1", UINT64_MAX, UINT64_MAX - 1u) == 0);
	CHECK(pass("allocs-per-msg=0.999999", UINT64_MAX - 1u, UINT64_MAX) == 0);
	CHECK(pass("allocs-per-msg=1000000", UINT64_MAX, 1) == 0);
	CHECK(pass("allocs-per-msg=0", 0, 0) == 1);
	CHECK(pass("allocs-per-msg=5", 1, 0) == 0);
	return 0;
}

static rr_status_t rm_visit(const char *name, void *ctx)
{
	char path[512];

	snprintf(path, sizeof(path), "%s/%s", (const char *) ctx, name);

	if (rr_file_unlink(path) != RR_OK) {
		rr_dir_list(path, rm_visit, path);
		rr_dir_remove(path);
	}

	return RR_OK;
}

static void clean(void)
{
	char base[] = WORK;

	if (rr_dir_list(WORK, rm_visit, base) == RR_OK) {
		rr_dir_remove(WORK);
	}

	rr_file_unlink(RECORD);
}

static int run_commit(char *budget)
{
	char *argv[] = {"commit", "--dir=" WORK, "--count=100", "--fsync=off",
	                "-o",     RECORD,        budget,        NULL};

	clean();
	optind = 1;
	return bench_commit(7, argv);
}

static int record_has(const char *text)
{
	char buf[16384];
	FILE *f = fopen(RECORD, "r");
	size_t n = f == NULL ? 0 : fread(buf, 1, sizeof(buf) - 1u, f);

	if (f != NULL) {
		fclose(f);
	}

	buf[n] = '\0';
	return strstr(buf, text) != NULL;
}

static int test_exit_and_record(void)
{
	/* commit of 100 messages with fsync off makes no sync. */
	CHECK(run_commit("--budget=syncs-per-msg=0") == CLI_EXIT_OK);
	CHECK(record_has("\"command\": \"commit\""));
	CHECK(record_has("\"durable\": false"));
	CHECK(record_has("\"messages\": 100, \"transactions\": 1,"));
	CHECK(record_has("\"syncs\": 0}"));
	CHECK(
	    record_has("{\"key\": \"syncs-per-msg\", \"limit\": \"0\", \"count\": 0, \"pass\": true}"));

	CHECK(run_commit("--budget=writes-per-msg=0") == BENCH_EXIT_BUDGET);
	CHECK(record_has("\"key\": \"writes-per-msg\", \"limit\": \"0\""));
	CHECK(record_has("\"pass\": false"));

	CHECK(run_commit("--budget=writes-per-msg=x") == CLI_EXIT_USAGE);

	char *twice[] = {"commit", "--dir=" WORK, "--budget=syncs-per-msg=0",
	                 "--budget=syncs-per-msg=1", NULL};

	clean();
	optind = 1;
	CHECK(bench_commit(4, twice) == CLI_EXIT_USAGE);
	clean();
	return 0;
}

int main(void)
{
	rr_log_set_level(RR_LOG_ERROR);
	CHECK(test_parse() == 0);
	CHECK(test_compare() == 0);
	CHECK(test_exit_and_record() == 0);
	return 0;
}
