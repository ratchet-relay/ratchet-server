/* SPDX-License-Identifier: AGPL-3.0-only */

#include <inttypes.h>
#include <string.h>

#include "rr_bench.h"

#define DECIMALS_MAX 6u
#define SUFFIX "-per-msg"

static const char *const names[BENCH_BUDGET_KEY_COUNT] = {
    "allocs", "alloc-bytes", "reads", "read-bytes", "writes", "write-bytes", "syncs"};

const char *bench_budget_name(bench_budget_key_t key)
{
	return names[key];
}

rr_status_t bench_budget_parse(const char *arg, bench_budget_t *out)
{
	const char *eq = strchr(arg, '=');
	size_t suffix = strlen(SUFFIX);

	if (eq == NULL || strlen(eq + 1) >= sizeof(out->text)) {
		return RR_ERR_INVALID;
	}

	size_t name_len = (size_t) (eq - arg);

	for (int k = 0; k < BENCH_BUDGET_KEY_COUNT; k++) {
		size_t len = strlen(names[k]);

		if (name_len == len + suffix && strncmp(arg, names[k], len) == 0 &&
		    strncmp(arg + len, SUFFIX, suffix) == 0) {
			out->key = (bench_budget_key_t) k;
			memcpy(out->text, eq + 1, strlen(eq + 1) + 1u);
			return bench_decimal_parse(eq + 1, DECIMALS_MAX, &out->num, &out->scale);
		}
	}

	return RR_ERR_INVALID;
}

uint64_t bench_budget_count(const bench_report_t *r, bench_budget_key_t key)
{
	switch (key) {
		case BENCH_BUDGET_ALLOCS:
			return r->allocs;
		case BENCH_BUDGET_ALLOC_BYTES:
			return r->alloc_bytes;
		case BENCH_BUDGET_READS:
			return r->io.read_calls;
		case BENCH_BUDGET_READ_BYTES:
			return r->io.read_bytes;
		case BENCH_BUDGET_WRITES:
			return r->io.write_calls;
		case BENCH_BUDGET_WRITE_BYTES:
			return r->io.write_bytes;
		default:
			return r->io.sync_calls;
	}
}

bool bench_budget_pass(const bench_budget_t *b, const bench_report_t *r)
{
	uint64_t count = bench_budget_count(r, b->key);

	if (r->messages == 0) {
		return count == 0;
	}

	return bench_frac_le(count, r->messages, b->num, b->scale);
}

bool bench_budget_print(FILE *out, const bench_budget_t *b, size_t n, const bench_report_t *r)
{
	bool all = true;

	for (size_t i = 0; i < n; i++) {
		bool pass = bench_budget_pass(&b[i], r);
		uint64_t count = bench_budget_count(r, b[i].key);

		fprintf(out, "  budget %s-per-msg <= %s: %s (%" PRIu64 " in %" PRIu64 " messages)\n",
		        bench_budget_name(b[i].key), b[i].text, pass ? "pass" : "FAILED", count,
		        r->messages);
		all = all && pass;
	}

	return all;
}
