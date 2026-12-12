/* SPDX-License-Identifier: AGPL-3.0-only */

#include <inttypes.h>
#include <stdarg.h>
#include <string.h>

#include "ratchet/core/macros.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/sysinfo.h"
#include "rr_bench.h"

typedef struct out_buf {
	char text[BENCH_RECORD_MAX];
	size_t len;
	bool full;
} out_buf_t;

static void put(out_buf_t *o, const char *fmt, ...) RR_PRINTF_LIKE(2, 3);

static void put(out_buf_t *o, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);

	int n = vsnprintf(o->text + o->len, sizeof(o->text) - o->len, fmt, ap);

	va_end(ap);

	if (n < 0 || (size_t) n >= sizeof(o->text) - o->len) {
		o->full = true;
		return;
	}

	o->len += (size_t) n;
}

/* A JSON string: quotes, backslashes and control characters are escaped. */
static void put_string(out_buf_t *o, const char *s)
{
	put(o, "\"");

	for (; *s != '\0'; s++) {
		unsigned char c = (unsigned char) *s;

		if (c == '"' || c == '\\') {
			put(o, "\\%c", c);
		} else if (c < 0x20u) {
			put(o, "\\u%04x", c);
		} else {
			put(o, "%c", c);
		}
	}

	put(o, "\"");
}

static void put_args(out_buf_t *o, const bench_run_t *run)
{
	char args[BENCH_RECORD_MAX / 2u];
	size_t len = 0;

	args[0] = '\0';

	size_t lines = run->profile != NULL ? run->profile->count : 0;

	for (size_t i = 0; i < (size_t) run->argc + lines && len < sizeof(args); i++) {
		const char *arg = i < lines ? run->profile->entries[i].text : run->argv[i - lines];
		int n = snprintf(args + len, sizeof(args) - len, "%s%s", i == 0 ? "" : " ", arg);

		len = n < 0 ? sizeof(args) : len + (size_t) n;
	}

	if (len >= sizeof(args)) {
		o->full = true;
	}

	put_string(o, args);
}

static void put_counts(out_buf_t *o, const bench_report_t *r)
{
	put(o, "\"counts\": {\"messages\": %" PRIu64 ", \"transactions\": %" PRIu64, r->messages,
	    r->transactions);

	for (int k = 0; k < BENCH_BUDGET_KEY_COUNT; k++) {
		put(o, ", \"%s\": %" PRIu64, bench_budget_name((bench_budget_key_t) k),
		    bench_budget_count(r, (bench_budget_key_t) k));
	}

	put(o,
	    "},\n \"timings_us\": {\"elapsed\": %" PRIu64 ", \"user\": %" PRIu64 ", \"sys\": %" PRIu64
	    "}",
	    r->elapsed_us, r->user_us, r->sys_us);

	const bench_repl_report_t *p = &r->repl;

	put(o,
	    ",\n \"replicate\": {\"frames\": %" PRIu64 ", \"frame_bytes\": %" PRIu64
	    ", \"fragments\": %" PRIu64 ", \"queue_peak\": %" PRIu64 ", \"bench_cpu_us\": %" PRIu64
	    ",\n  \"commits\": %" PRIu64 ", \"commit_total_us\": %" PRIu64
	    ", \"commit_max_us\": %" PRIu64 ", \"threads_max\": %" PRIu64
	    ", \"ctx_voluntary\": %" PRIu64 ", \"ctx_involuntary\": %" PRIu64 "}",
	    p->frames, p->frame_bytes, p->fragments, p->queue_peak, p->bench_cpu_us, p->commits,
	    p->commit_total_us, p->commit_max_us, p->threads_max, p->ctx_voluntary, p->ctx_involuntary);
}

static void put_budgets(out_buf_t *o, const bench_run_t *run, const bench_report_t *r)
{
	put(o, ",\n \"budgets\": [");

	for (size_t i = 0; i < run->budget_count; i++) {
		const bench_budget_t *b = &run->budgets[i];

		put(o, "%s{\"key\": \"%s-per-msg\", \"limit\": ", i == 0 ? "" : ", ",
		    bench_budget_name(b->key));
		put_string(o, b->text);
		put(o, ", \"count\": %" PRIu64 ", \"pass\": %s}", bench_budget_count(r, b->key),
		    bench_budget_pass(b, r) ? "true" : "false");
	}

	put(o, "]");
}

static rr_status_t write_file(const char *path, const out_buf_t *o)
{
	rr_file_t f = {.fd = -1};
	rr_status_t st = rr_file_open(path, RR_FILE_WRITE | RR_FILE_CREATE, &f);

	if (st == RR_OK) {
		st = rr_file_truncate(&f, 0);
	}

	if (st == RR_OK) {
		st = rr_file_pwrite(&f, o->text, o->len, 0);
	}

	rr_file_close(&f);
	return st;
}

rr_status_t bench_record_write(const char *path, const bench_run_t *run, const bench_report_t *r)
{
	static out_buf_t o;
	rr_sysinfo_t sys;
	rr_status_t st = rr_sysinfo_get(&sys);

	if (st != RR_OK) {
		return st;
	}

	/* macOS syncs with F_FULLFSYNC, so its sync latency does not compare with Linux. */
	bool fsync_valid = strcmp(sys.os, "Darwin") != 0;

	o.len = 0;
	o.full = false;
	put(&o, "{\"format\": %u, \"tool\": \"rr_bench %s\", \"git\": ", BENCH_RECORD_FORMAT,
	    RR_BENCH_VERSION);
	put_string(&o, RR_BENCH_GIT);
	put(&o, ", \"git_dirty\": %s,\n \"command\": ", RR_BENCH_GIT_DIRTY ? "true" : "false");
	put_string(&o, run->command);
	put(&o, ", \"args\": ");
	put_args(&o, run);
	put(&o, ",\n \"platform\": ");
	put_string(&o, sys.os);
	put(&o, ", \"release\": ");
	put_string(&o, sys.release);
	put(&o, ", \"machine\": ");
	put_string(&o, sys.machine);
	put(&o, ", \"compiler\": ");
	put_string(&o, RR_BENCH_COMPILER);
	put(&o, ", \"build\": ");
	put_string(&o, RR_BENCH_BUILD_TYPE);
	put(&o, ",\n \"sanitizers\": %s, \"fsync_valid\": %s, \"durable\": %s,\n ",
	    RR_BENCH_SANITIZERS ? "true" : "false", fsync_valid ? "true" : "false",
	    run->durable ? "true" : "false");
	put_counts(&o, r);
	put_budgets(&o, run, r);
	put(&o, "}\n");

	return o.full ? RR_ERR_INVALID : write_file(path, &o);
}
