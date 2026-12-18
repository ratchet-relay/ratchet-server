/* SPDX-License-Identifier: AGPL-3.0-only */

#include <inttypes.h>
#include <stdarg.h>
#include <string.h>

#include "client_version_string.h"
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

/* The profile lines, then the flags, separated by spaces. RR_ERR_INVALID when they do not fit. */
static rr_status_t join_args(const bench_run_t *run, char *args, size_t cap)
{
	size_t len = 0;

	args[0] = '\0';

	size_t lines = run->profile != NULL ? run->profile->count : 0;

	for (size_t i = 0; i < (size_t) run->argc + lines && len < cap; i++) {
		const char *arg = i < lines ? run->profile->entries[i].text : run->argv[i - lines];
		int n = snprintf(args + len, cap - len, "%s%s", i == 0 ? "" : " ", arg);

		len = n < 0 ? cap : len + (size_t) n;
	}

	return len < cap ? RR_OK : RR_ERR_INVALID;
}

/* Only the buckets that hold a value, as [lower bound, count], rising. */
static void put_hist(out_buf_t *o, const char *key, const bench_hist_t *h)
{
	unsigned on_line = 0;

	put(o,
	    ",\n \"%s\": {\"count\": %" PRIu64 ", \"min\": %" PRIu64 ", \"max\": %" PRIu64
	    ", \"sum\": %" PRIu64 ", \"overflow\": %" PRIu64 ",\n  \"buckets\": [",
	    key, h->count, h->min, h->max, h->sum, h->overflow);

	for (uint32_t i = 0; i < BENCH_HIST_BUCKETS; i++) {
		if (h->buckets[i] == 0) {
			continue;
		}

		put(o, "%s[%" PRIu64 ", %" PRIu64 "]",
		    on_line == 0        ? ""
		    : on_line % 8u == 0 ? ",\n   "
		                        : ", ",
		    bench_hist_lower(i), h->buckets[i]);
		on_line++;
	}

	put(o, "]}");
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

	const bench_conn_report_t *c = &r->conn;

	put(o,
	    ",\n \"connect\": {\"connections\": %" PRIu64 ", \"attempts\": %" PRIu64
	    ", \"errors\": %" PRIu64 ", \"held\": %" PRIu64 "}",
	    c->connections, c->attempts, c->errors, c->held);

	const bench_pub_report_t *u = &r->pub;

	put(o,
	    ",\n \"publish\": {\"connections\": %" PRIu64 ", \"requests\": %" PRIu64
	    ", \"errors\": %" PRIu64 ", \"conflicts\": %" PRIu64 ", \"redirects\": %" PRIu64
	    ", \"window_full\": %" PRIu64 ",\n  \"drain_us\": %" PRIu64 ", \"batch\": %" PRIu64
	    ", \"txn\": %" PRIu64 ", \"ack_none\": %" PRIu64 ", \"message_size\": %" PRIu64
	    ",\n  \"client\": \"%s\"}",
	    u->connections, u->requests, u->errors, u->conflicts, u->redirects, u->window_full,
	    u->drain_us, u->batch, u->txn, u->ack_none, u->message_size,
	    u->library != 0 ? "library" : "frames");

	const bench_cons_report_t *k = &r->cons;

	put(o,
	    ",\n \"consume\": {\"connections\": %" PRIu64 ", \"ack_every\": %" PRIu64
	    ", \"batch_max\": %" PRIu64 ", \"batch_bytes\": %" PRIu64 ", \"batches\": %" PRIu64
	    ", \"acks\": %" PRIu64 ",\n  \"value_bytes\": %" PRIu64 ", \"backlog\": %" PRIu64
	    ", \"sources\": %" PRIu64 ", \"redelivered\": %" PRIu64 ", \"topic_gaps\": %" PRIu64
	    ", \"topic_repeats\": %" PRIu64 ",\n  \"time_back\": %" PRIu64 ", \"txn_breaks\": %" PRIu64
	    ", \"foreign\": %" PRIu64 ", \"source_gaps\": %" PRIu64 ", \"source_back\": %" PRIu64
	    ", \"sources_full\": %" PRIu64 ",\n  \"ended\": %" PRIu64 ", \"lost\": %" PRIu64
	    ", \"stalls\": %" PRIu64,
	    k->connections, k->ack_every, k->batch_max, k->batch_bytes, k->batches, k->acks,
	    k->value_bytes, k->backlog, k->sources, k->redelivered, k->topic_gaps, k->topic_repeats,
	    k->time_back, k->txn_breaks, k->foreign, k->source_gaps, k->source_back, k->sources_full,
	    k->ended, k->lost, k->stalls);
	put_hist(o, "e2e_us", &r->e2e);
	put(o, "}");
	put_hist(o, "latency_us", &r->latency);
}

static void put_budgets(out_buf_t *o, const bench_budget_t *budgets, size_t count,
                        const bench_report_t *r)
{
	put(o, ",\n \"budgets\": [");

	for (size_t i = 0; i < count; i++) {
		const bench_budget_t *b = &budgets[i];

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

rr_status_t bench_record_save(const char *path, const bench_record_t *rec,
                              const bench_budget_t *budgets, size_t budget_count)
{
	static out_buf_t o;

	o.len = 0;
	o.full = false;
	put(&o, "{\"format\": %u, \"tool\": ", BENCH_RECORD_FORMAT);
	put_string(&o, rec->tool);
	put(&o, ", \"git\": ");
	put_string(&o, rec->git);
	put(&o, ", \"git_dirty\": %s,\n \"command\": ", rec->git_dirty ? "true" : "false");
	put_string(&o, rec->command);
	put(&o, ", \"args\": ");
	put_string(&o, rec->args);
	put(&o, ", \"merged\": %" PRIu64 ",\n \"platform\": ", rec->merged);
	put_string(&o, rec->platform);
	put(&o, ", \"release\": ");
	put_string(&o, rec->release);
	put(&o, ", \"machine\": ");
	put_string(&o, rec->machine);
	put(&o, ", \"compiler\": ");
	put_string(&o, rec->compiler);
	put(&o, ", \"build\": ");
	put_string(&o, rec->build);
	put(&o, ",\n \"sanitizers\": %s, \"fsync_valid\": %s, \"durable\": %s,\n ",
	    rec->sanitizers ? "true" : "false", rec->fsync_valid ? "true" : "false",
	    rec->durable ? "true" : "false");
	put_counts(&o, &rec->report);
	put_budgets(&o, budgets, budget_count, &rec->report);
	put(&o, "}\n");

	return o.full ? RR_ERR_INVALID : write_file(path, &o);
}

/* Copy s into out; false when it does not fit. */
static bool copy(char *out, size_t cap, const char *s)
{
	int n = snprintf(out, cap, "%s", s);

	return n >= 0 && (size_t) n < cap;
}

rr_status_t bench_record_write(const char *path, const bench_run_t *run, const bench_report_t *r)
{
	static bench_record_t rec;
	rr_sysinfo_t sys;
	rr_status_t st = rr_sysinfo_get(&sys);

	if (st != RR_OK) {
		return st;
	}

	memset(&rec, 0, sizeof(rec));
	snprintf(rec.tool, sizeof(rec.tool), "rr_bench %s", RRC_BUILD_VERSION_STRING);

	/* macOS syncs with F_FULLFSYNC, so its sync latency does not compare with Linux. */
	rec.fsync_valid = strcmp(sys.os, "Darwin") != 0;
	rec.git_dirty = RR_BENCH_GIT_DIRTY;
	rec.sanitizers = RR_BENCH_SANITIZERS;
	rec.durable = run->durable;
	rec.merged = 1;
	rec.report = *r;

	bool fits = copy(rec.git, sizeof(rec.git), RR_BENCH_GIT) &&
	            copy(rec.command, sizeof(rec.command), run->command) &&
	            copy(rec.platform, sizeof(rec.platform), sys.os) &&
	            copy(rec.release, sizeof(rec.release), sys.release) &&
	            copy(rec.machine, sizeof(rec.machine), sys.machine) &&
	            copy(rec.compiler, sizeof(rec.compiler), RR_BENCH_COMPILER) &&
	            copy(rec.build, sizeof(rec.build), RR_BENCH_BUILD_TYPE) &&
	            join_args(run, rec.args, sizeof(rec.args)) == RR_OK;

	return fits ? bench_record_save(path, &rec, run->budgets, run->budget_count) : RR_ERR_INVALID;
}
