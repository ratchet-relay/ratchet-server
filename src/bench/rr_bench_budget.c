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

/* Digits with an optional point and at most DECIMALS_MAX decimals, as num / scale. */
static rr_status_t parse_limit(const char *s, uint64_t *num, uint64_t *scale)
{
	uint64_t v = 0;
	uint64_t sc = 1;
	unsigned digits = 0;
	unsigned decimals = 0;
	bool point = false;

	for (; *s != '\0'; s++) {
		if (*s == '.' && !point) {
			point = true;
			continue;
		}

		if (*s < '0' || *s > '9' || v > (UINT64_MAX - 9u) / 10u) {
			return RR_ERR_INVALID;
		}

		if (point && ++decimals > DECIMALS_MAX) {
			return RR_ERR_INVALID;
		}

		v = v * 10u + (uint64_t) (*s - '0');
		sc *= point ? 10u : 1u;
		digits++;
	}

	if (digits == 0 || (point && decimals == 0)) {
		return RR_ERR_INVALID;
	}

	*num = v;
	*scale = sc;
	return RR_OK;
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
			return parse_limit(eq + 1, &out->num, &out->scale);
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

/* a / b <= c / d, exactly, by comparing the continued fractions. b and d are above 0. */
static bool frac_le(uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
	for (;;) {
		uint64_t qa = a / b;
		uint64_t qc = c / d;

		if (qa != qc) {
			return qa < qc;
		}

		uint64_t ra = a % b;
		uint64_t rc = c % d;

		if (ra == 0) {
			return true;
		}

		if (rc == 0) {
			return false;
		}

		/* ra / b <= rc / d is the same as d / rc <= b / ra. */
		uint64_t old_b = b;

		a = d;
		b = rc;
		c = old_b;
		d = ra;
	}
}

bool bench_budget_pass(const bench_budget_t *b, const bench_report_t *r)
{
	uint64_t count = bench_budget_count(r, b->key);

	if (r->messages == 0) {
		return count == 0;
	}

	return frac_le(count, r->messages, b->num, b->scale);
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
