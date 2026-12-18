/* SPDX-License-Identifier: AGPL-3.0-only */

#include <inttypes.h>
#include <string.h>

#include "rr_bench.h"

#define THRESHOLD_DECIMALS 2u

static const char *const other_names[] = {
    "elapsed",    "user",        "sys",        "frames", "frame-bytes", "fragments", "rest-cpu",
    "queue-peak", "commit-mean", "commit-max", "p50",    "p99",         "p999",      "latency-max"};

_Static_assert(sizeof(other_names) / sizeof(other_names[0]) ==
                   BENCH_METRIC_COUNT - BENCH_METRIC_ELAPSED,
               "a name for each metric");

const char *bench_metric_name(int metric)
{
	return metric < BENCH_BUDGET_KEY_COUNT ? bench_budget_name((bench_budget_key_t) metric)
	                                       : other_names[metric - BENCH_METRIC_ELAPSED];
}

bool bench_metric_per_run(int metric)
{
	return metric == BENCH_METRIC_QUEUE_PEAK || metric == BENCH_METRIC_COMMIT_MEAN ||
	       metric == BENCH_METRIC_COMMIT_MAX || metric >= BENCH_METRIC_P50;
}

uint64_t bench_metric_value(const bench_report_t *r, int metric)
{
	const bench_repl_report_t *p = &r->repl;
	uint64_t cpu = r->user_us + r->sys_us;

	switch (metric) {
		case BENCH_METRIC_ELAPSED:
			return r->elapsed_us;
		case BENCH_METRIC_USER:
			return r->user_us;
		case BENCH_METRIC_SYS:
			return r->sys_us;
		case BENCH_METRIC_FRAMES:
			return p->frames;
		case BENCH_METRIC_FRAME_BYTES:
			return p->frame_bytes;
		case BENCH_METRIC_FRAGMENTS:
			return p->fragments;
		case BENCH_METRIC_REST_CPU:
			return cpu > p->bench_cpu_us ? cpu - p->bench_cpu_us : 0;
		case BENCH_METRIC_QUEUE_PEAK:
			return p->queue_peak;
		case BENCH_METRIC_COMMIT_MEAN:
			return p->commits == 0 ? 0 : p->commit_total_us / p->commits;
		case BENCH_METRIC_COMMIT_MAX:
			return p->commit_max_us;
		case BENCH_METRIC_P50:
			return bench_hist_percentile(&r->latency, 500000u);
		case BENCH_METRIC_P99:
			return bench_hist_percentile(&r->latency, 990000u);
		case BENCH_METRIC_P999:
			return bench_hist_percentile(&r->latency, 999000u);
		case BENCH_METRIC_LATENCY_MAX:
			return r->latency.max;
		default:
			return bench_budget_count(r, (bench_budget_key_t) metric);
	}
}

rr_status_t bench_metric_parse(const char *list, bool sel[BENCH_METRIC_COUNT])
{
	memset(sel, 0, sizeof(bool) * BENCH_METRIC_COUNT);

	for (const char *p = list;;) {
		const char *comma = strchr(p, ',');
		size_t len = comma == NULL ? strlen(p) : (size_t) (comma - p);
		int found = -1;

		for (int m = 0; m < BENCH_METRIC_COUNT && found < 0; m++) {
			const char *name = bench_metric_name(m);

			found = strlen(name) == len && strncmp(p, name, len) == 0 ? m : -1;
		}

		if (found < 0 || sel[found]) {
			return RR_ERR_INVALID;
		}

		sel[found] = true;

		if (comma == NULL) {
			return RR_OK;
		}

		p = comma + 1;
	}
}

rr_status_t bench_threshold_parse(const char *arg, bench_threshold_t *out)
{
	size_t len = strlen(arg);

	if (len >= sizeof(out->text)) {
		return RR_ERR_INVALID;
	}

	memcpy(out->text, arg, len + 1u);
	return bench_decimal_parse(arg, THRESHOLD_DECIMALS, &out->num, &out->scale);
}

rr_status_t bench_compare_regressed(uint64_t old_v, uint64_t old_n, uint64_t new_v, uint64_t new_n,
                                    const bench_threshold_t *t, bool *out)
{
	/* new_v / new_n <= old_v * (k + num) / (old_n * k), with k = 100 * scale. */
	uint64_t k = 100u * t->scale;

	if (t->num > UINT64_MAX - k) {
		return RR_ERR_LIMIT;
	}

	uint64_t m = k + t->num;

	if ((old_v != 0 && m > UINT64_MAX / old_v) || old_n > UINT64_MAX / k) {
		return RR_ERR_LIMIT;
	}

	*out = !bench_frac_le(new_v, new_n, old_v * m, old_n * k);
	return RR_OK;
}

static void warn_if(FILE *err, const char *what, const char *a, const char *b)
{
	if (strcmp(a, b) != 0) {
		fprintf(err, "rr_bench: warning: the runs differ in %s (%s, %s)\n", what, a, b);
	}
}

/* The tool text up to "+<commit>": two commits of one line are one tool; "git" names the commit. */
static void warn_if_other_tool(FILE *err, const char *a, const char *b)
{
	size_t a_len = strcspn(a, "+");
	size_t b_len = strcspn(b, "+");

	if (a_len != b_len || strncmp(a, b, a_len) != 0) {
		fprintf(err, "rr_bench: warning: the runs differ in tool (%s, %s)\n", a, b);
	}
}

static const char *yes_no(bool v)
{
	return v ? "true" : "false";
}

static rr_status_t refuse(FILE *err, const char *what, const char *a, const char *b)
{
	fprintf(err, "rr_bench: cannot compare runs of another %s (%s, %s)\n", what, a, b);
	return RR_ERR_INVALID;
}

rr_status_t bench_compare_check(const bench_record_t *old_r, const bench_record_t *new_r, FILE *err)
{
	if (strcmp(old_r->platform, new_r->platform) != 0) {
		return refuse(err, "platform", old_r->platform, new_r->platform);
	}

	if (strcmp(old_r->machine, new_r->machine) != 0) {
		return refuse(err, "machine", old_r->machine, new_r->machine);
	}

	if (strcmp(old_r->command, new_r->command) != 0) {
		return refuse(err, "command", old_r->command, new_r->command);
	}

	if (old_r->report.pub.library != new_r->report.pub.library) {
		return refuse(err, "client", old_r->report.pub.library != 0 ? "library" : "frames",
		              new_r->report.pub.library != 0 ? "library" : "frames");
	}

	if (old_r->report.messages == 0 || new_r->report.messages == 0) {
		fprintf(err, "rr_bench: cannot compare a run of 0 messages\n");
		return RR_ERR_INVALID;
	}

	warn_if_other_tool(err, old_r->tool, new_r->tool);
	warn_if(err, "args", old_r->args, new_r->args);
	warn_if(err, "release", old_r->release, new_r->release);
	warn_if(err, "compiler", old_r->compiler, new_r->compiler);
	warn_if(err, "build", old_r->build, new_r->build);
	warn_if(err, "sanitizers", yes_no(old_r->sanitizers), yes_no(new_r->sanitizers));
	warn_if(err, "durable", yes_no(old_r->durable), yes_no(new_r->durable));
	warn_if(err, "git_dirty", yes_no(old_r->git_dirty), yes_no(new_r->git_dirty));

	if (old_r->merged != new_r->merged) {
		fprintf(err, "rr_bench: warning: the runs differ in merged (%" PRIu64 ", %" PRIu64 ")\n",
		        old_r->merged, new_r->merged);
	}

	return RR_OK;
}

static void delta_text(char *out, size_t cap, double old_v, double new_v)
{
	if (old_v == 0.0) {
		snprintf(out, cap, "%s", new_v == 0.0 ? "0.00%" : "from 0");
		return;
	}

	snprintf(out, cap, "%+.2f%%", (new_v / old_v - 1.0) * 100.0);
}

rr_status_t bench_compare_print(FILE *out, const bench_record_t *old_r, const bench_record_t *new_r,
                                const bool sel[BENCH_METRIC_COUNT], const bench_threshold_t *t,
                                bool *regressed)
{
	const bench_report_t *a = &old_r->report;
	const bench_report_t *b = &new_r->report;

	*regressed = false;
	fprintf(out, "compare %s: git %s%s, %" PRIu64 " messages -> git %s%s, %" PRIu64 " messages\n",
	        old_r->command, old_r->git, old_r->git_dirty ? " (dirty)" : "", a->messages, new_r->git,
	        new_r->git_dirty ? " (dirty)" : "", b->messages);
	fprintf(out, "  %-12s %16s %16s %10s\n", "per message", "old", "new", "change");

	for (int m = 0; m < BENCH_METRIC_COUNT; m++) {
		if (!sel[m]) {
			continue;
		}

		uint64_t old_v = bench_metric_value(a, m);
		uint64_t new_v = bench_metric_value(b, m);
		uint64_t old_n = bench_metric_per_run(m) ? 1u : a->messages;
		uint64_t new_n = bench_metric_per_run(m) ? 1u : b->messages;
		bool worse = false;

		if (t != NULL) {
			rr_status_t st = bench_compare_regressed(old_v, old_n, new_v, new_n, t, &worse);

			if (st != RR_OK) {
				fprintf(stderr, "rr_bench: %s is too large to compare exactly (--threshold = %s)\n",
				        bench_metric_name(m), t->text);
				return st;
			}
		}

		double old_per = (double) old_v / (double) old_n;
		double new_per = (double) new_v / (double) new_n;
		char delta[32];
		const char *mark = "";

		delta_text(delta, sizeof(delta), old_per, new_per);

		if (m == BENCH_METRIC_ELAPSED && !old_r->fsync_valid) {
			mark = "   (timing, fsync latency not valid on this platform)";
		} else if (m == BENCH_METRIC_QUEUE_PEAK) {
			mark = "   (bytes, per run)";
		} else if (bench_metric_per_run(m)) {
			mark = "   (timing, us, per run)";
		} else if (m >= BENCH_METRIC_ELAPSED && m <= BENCH_METRIC_SYS) {
			mark = "   (timing, us)";
		} else if (m == BENCH_METRIC_REST_CPU) {
			mark = "   (timing, us, threads other than the ticking one)";
		} else if (m > BENCH_METRIC_SYS) {
			mark = "   (count, varies with heartbeats)";
		}

		fprintf(out, "  %-12s %16.3f %16.3f %10s%s", bench_metric_name(m), old_per, new_per, delta,
		        mark);

		if (worse) {
			fprintf(out, "   REGRESSED, above +%s%%", t->text);
		}

		fprintf(out, "\n");
		*regressed = *regressed || worse;
	}

	return RR_OK;
}
