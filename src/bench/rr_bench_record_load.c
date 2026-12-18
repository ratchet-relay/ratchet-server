/* SPDX-License-Identifier: AGPL-3.0-only */

#include <inttypes.h>
#include <string.h>

#include "ratchet/core/macros.h"
#include "ratchet/platform/file.h"
#include "rr_bench.h"

#define KEY_MAX 32u

typedef struct reader {
	const char *start;
	const char *p;
	const char *end;
	const char *path;
} reader_t;

typedef enum field_kind { FIELD_STRING, FIELD_U64, FIELD_BOOL, FIELD_SUB } field_kind_t;

typedef rr_status_t (*sub_fn)(reader_t *rd, void *ctx);

typedef struct field {
	const char *name;
	field_kind_t kind;
	void *out;
	size_t cap; /* FIELD_STRING: the size of out */
	sub_fn sub;
	bool seen;
} field_t;

static rr_status_t bad(const reader_t *rd, const char *why)
{
	fprintf(stderr, "rr_bench: not a run record: %s at byte %td (%s)\n", why, rd->p - rd->start,
	        rd->path);
	return RR_ERR_CORRUPT;
}

static void skip_space(reader_t *rd)
{
	while (rd->p < rd->end &&
	       (*rd->p == ' ' || *rd->p == '\n' || *rd->p == '\t' || *rd->p == '\r')) {
		rd->p++;
	}
}

/* Skip space, then take c when it comes next. */
static bool take(reader_t *rd, char c)
{
	skip_space(rd);

	if (rd->p < rd->end && *rd->p == c) {
		rd->p++;
		return true;
	}

	return false;
}

static int hex(char c)
{
	if (c >= '0' && c <= '9') {
		return c - '0';
	}

	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}

	if (c >= 'A' && c <= 'F') {
		return c - 'A' + 10;
	}

	return -1;
}

/* The escapes of the writer only: \" \\ and \u0001 to \u001f. */
static rr_status_t read_string(reader_t *rd, char *out, size_t cap)
{
	size_t len = 0;

	if (!take(rd, '"')) {
		return bad(rd, "a string was expected");
	}

	for (;;) {
		if (rd->p == rd->end) {
			return bad(rd, "the string does not end");
		}

		unsigned char c = (unsigned char) *rd->p++;

		if (c == '"') {
			break;
		}

		if (c < 0x20u) {
			return bad(rd, "a control character in a string");
		}

		if (c == '\\') {
			if (rd->p == rd->end) {
				return bad(rd, "the string does not end");
			}

			c = (unsigned char) *rd->p++;

			if (c == 'u') {
				if (rd->end - rd->p < 4 || rd->p[0] != '0' || rd->p[1] != '0') {
					return bad(rd, "an escape the writer does not make");
				}

				int hi = hex(rd->p[2]);
				int lo = hex(rd->p[3]);

				if (hi < 0 || lo < 0 || hi * 16 + lo == 0 || hi * 16 + lo >= 0x20) {
					return bad(rd, "an escape the writer does not make");
				}

				c = (unsigned char) (hi * 16 + lo);
				rd->p += 4;
			} else if (c != '"' && c != '\\') {
				return bad(rd, "an escape the writer does not make");
			}
		}

		if (len + 1u >= cap) {
			return bad(rd, "the string is too long");
		}

		out[len++] = (char) c;
	}

	out[len] = '\0';
	return RR_OK;
}

static rr_status_t read_u64(reader_t *rd, uint64_t *out)
{
	uint64_t v = 0;
	const char *first;

	skip_space(rd);
	first = rd->p;

	while (rd->p < rd->end && *rd->p >= '0' && *rd->p <= '9') {
		uint64_t d = (uint64_t) (*rd->p - '0');

		if (v > (UINT64_MAX - d) / 10u) {
			return bad(rd, "the number is too large");
		}

		v = v * 10u + d;
		rd->p++;
	}

	if (rd->p == first) {
		return bad(rd, "a number was expected");
	}

	if (*first == '0' && rd->p - first > 1) {
		return bad(rd, "a number has a leading zero");
	}

	*out = v;
	return RR_OK;
}

static rr_status_t read_bool(reader_t *rd, bool *out)
{
	skip_space(rd);

	size_t left = (size_t) (rd->end - rd->p);

	if (left >= 4u && memcmp(rd->p, "true", 4) == 0) {
		rd->p += 4;
		*out = true;
		return RR_OK;
	}

	if (left >= 5u && memcmp(rd->p, "false", 5) == 0) {
		rd->p += 5;
		*out = false;
		return RR_OK;
	}

	return bad(rd, "true or false was expected");
}

static rr_status_t read_value(reader_t *rd, field_t *f)
{
	switch (f->kind) {
		case FIELD_STRING:
			return read_string(rd, f->out, f->cap);
		case FIELD_U64:
			return read_u64(rd, f->out);
		case FIELD_BOOL:
			return read_bool(rd, f->out);
		default:
			return f->sub(rd, f->out);
	}
}

/* An object with exactly these keys, each once, in any order. */
static rr_status_t read_object(reader_t *rd, field_t *fields, size_t n)
{
	char key[KEY_MAX];

	if (!take(rd, '{')) {
		return bad(rd, "an object was expected");
	}

	do {
		rr_status_t st = read_string(rd, key, sizeof(key));

		if (st != RR_OK) {
			return st;
		}

		field_t *f = NULL;

		for (size_t i = 0; i < n && f == NULL; i++) {
			f = strcmp(fields[i].name, key) == 0 ? &fields[i] : NULL;
		}

		if (f == NULL) {
			return bad(rd, "an unknown key");
		}

		if (f->seen) {
			return bad(rd, "a key is repeated");
		}

		f->seen = true;

		if (!take(rd, ':')) {
			return bad(rd, "a colon was expected");
		}

		st = read_value(rd, f);

		if (st != RR_OK) {
			return st;
		}
	} while (take(rd, ','));

	if (!take(rd, '}')) {
		return bad(rd, "a comma or the end of the object was expected");
	}

	for (size_t i = 0; i < n; i++) {
		if (!fields[i].seen) {
			fprintf(stderr, "rr_bench: not a run record: the key %s is missing (%s)\n",
			        fields[i].name, rd->path);
			return RR_ERR_CORRUPT;
		}
	}

	return RR_OK;
}

static field_t str(const char *name, char *out, size_t cap)
{
	return (field_t) {.name = name, .kind = FIELD_STRING, .out = out, .cap = cap};
}

static field_t u64(const char *name, uint64_t *out)
{
	return (field_t) {.name = name, .kind = FIELD_U64, .out = out};
}

static field_t flag(const char *name, bool *out)
{
	return (field_t) {.name = name, .kind = FIELD_BOOL, .out = out};
}

static field_t sub(const char *name, sub_fn fn, void *ctx)
{
	return (field_t) {.name = name, .kind = FIELD_SUB, .out = ctx, .sub = fn};
}

static rr_status_t read_counts(reader_t *rd, void *ctx)
{
	bench_report_t *r = ctx;
	uint64_t v[BENCH_BUDGET_KEY_COUNT] = {0};
	field_t f[2 + BENCH_BUDGET_KEY_COUNT];

	f[0] = u64("messages", &r->messages);
	f[1] = u64("transactions", &r->transactions);

	for (int k = 0; k < BENCH_BUDGET_KEY_COUNT; k++) {
		f[2 + k] = u64(bench_budget_name((bench_budget_key_t) k), &v[k]);
	}

	rr_status_t st = read_object(rd, f, sizeof(f) / sizeof(f[0]));

	if (st == RR_OK) {
		r->allocs = v[BENCH_BUDGET_ALLOCS];
		r->alloc_bytes = v[BENCH_BUDGET_ALLOC_BYTES];
		r->io.read_calls = v[BENCH_BUDGET_READS];
		r->io.read_bytes = v[BENCH_BUDGET_READ_BYTES];
		r->io.write_calls = v[BENCH_BUDGET_WRITES];
		r->io.write_bytes = v[BENCH_BUDGET_WRITE_BYTES];
		r->io.sync_calls = v[BENCH_BUDGET_SYNCS];
	}

	return st;
}

static rr_status_t read_timings(reader_t *rd, void *ctx)
{
	bench_report_t *r = ctx;
	field_t f[] = {u64("elapsed", &r->elapsed_us), u64("user", &r->user_us),
	               u64("sys", &r->sys_us)};

	return read_object(rd, f, sizeof(f) / sizeof(f[0]));
}

static rr_status_t read_replicate(reader_t *rd, void *ctx)
{
	bench_repl_report_t *p = ctx;
	field_t f[] = {u64("frames", &p->frames),
	               u64("frame_bytes", &p->frame_bytes),
	               u64("fragments", &p->fragments),
	               u64("queue_peak", &p->queue_peak),
	               u64("bench_cpu_us", &p->bench_cpu_us),
	               u64("commits", &p->commits),
	               u64("commit_total_us", &p->commit_total_us),
	               u64("commit_max_us", &p->commit_max_us),
	               u64("threads_max", &p->threads_max),
	               u64("ctx_voluntary", &p->ctx_voluntary),
	               u64("ctx_involuntary", &p->ctx_involuntary)};

	return read_object(rd, f, sizeof(f) / sizeof(f[0]));
}

static rr_status_t read_connect(reader_t *rd, void *ctx)
{
	bench_conn_report_t *p = ctx;
	field_t f[] = {u64("connections", &p->connections), u64("attempts", &p->attempts),
	               u64("errors", &p->errors), u64("held", &p->held)};
	rr_status_t st = read_object(rd, f, sizeof(f) / sizeof(f[0]));

	if (st == RR_OK && (p->errors > p->attempts || p->held > p->attempts - p->errors)) {
		return bad(rd, "the connect counts do not add up");
	}

	return st;
}

static rr_status_t read_publish(reader_t *rd, void *ctx)
{
	bench_pub_report_t *p = ctx;
	char client[16];
	field_t f[] = {u64("connections", &p->connections),
	               u64("requests", &p->requests),
	               u64("errors", &p->errors),
	               u64("conflicts", &p->conflicts),
	               u64("redirects", &p->redirects),
	               u64("window_full", &p->window_full),
	               u64("drain_us", &p->drain_us),
	               u64("batch", &p->batch),
	               u64("txn", &p->txn),
	               u64("ack_none", &p->ack_none),
	               u64("message_size", &p->message_size),
	               str("client", client, sizeof(client))};
	rr_status_t st = read_object(rd, f, sizeof(f) / sizeof(f[0]));

	if (st == RR_OK) {
		p->library = strcmp(client, "library") == 0 ? 1u : 0u;

		if (p->library == 0 && strcmp(client, "frames") != 0) {
			return bad(rd, "client is frames or library");
		}
	}

	if (st == RR_OK && (p->errors > p->requests || p->txn > 1u || p->ack_none > 1u ||
	                    (p->txn == 1u && p->ack_none == 1u) || p->batch > BENCH_PUB_BATCH_MAX ||
	                    (p->batch > 1u && p->txn == 0) ||
	                    (p->library == 1u && (p->txn == 1u || p->ack_none == 1u)))) {
		return bad(rd, "the publish counts do not add up");
	}

	return st;
}

static rr_status_t read_latency(reader_t *rd, void *ctx);

static rr_status_t read_consume(reader_t *rd, void *ctx)
{
	bench_report_t *r = ctx;
	bench_cons_report_t *p = &r->cons;
	field_t f[] = {u64("connections", &p->connections),
	               u64("ack_every", &p->ack_every),
	               u64("batch_max", &p->batch_max),
	               u64("batch_bytes", &p->batch_bytes),
	               u64("batches", &p->batches),
	               u64("acks", &p->acks),
	               u64("value_bytes", &p->value_bytes),
	               u64("backlog", &p->backlog),
	               u64("sources", &p->sources),
	               u64("redelivered", &p->redelivered),
	               u64("topic_gaps", &p->topic_gaps),
	               u64("topic_repeats", &p->topic_repeats),
	               u64("time_back", &p->time_back),
	               u64("txn_breaks", &p->txn_breaks),
	               u64("foreign", &p->foreign),
	               u64("source_gaps", &p->source_gaps),
	               u64("source_back", &p->source_back),
	               u64("sources_full", &p->sources_full),
	               u64("ended", &p->ended),
	               u64("lost", &p->lost),
	               u64("stalls", &p->stalls),
	               sub("e2e_us", read_latency, &r->e2e)};

	return read_object(rd, f, sizeof(f) / sizeof(f[0]));
}

/* Each consumed message is timed or backlog, and only a timed one can have an e2e time. */
static rr_status_t check_consume(const reader_t *rd, const bench_report_t *r)
{
	const bench_cons_report_t *p = &r->cons;

	if (p->connections == 0) {
		return p->ack_every == 0 && p->batches == 0 && r->e2e.count == 0
		           ? RR_OK
				   : bad(rd, "consume counts without consumers");
	}

	if (p->ack_every == 0 || p->ack_every > BENCH_CONS_ACK_EVERY_MAX ||
	    p->batch_max > RRC_BATCH_MESSAGES_MAX || p->backlog > r->messages ||
	    r->messages - p->backlog != r->latency.count || r->e2e.count > r->latency.count ||
	    p->batches != r->transactions) {
		return bad(rd, "the consume counts do not add up");
	}

	return RR_OK;
}

/* [[LOWER, COUNT], ...]: each LOWER a bucket bound above the one before, each COUNT above 0. */
static rr_status_t read_buckets(reader_t *rd, void *ctx)
{
	bench_hist_t *h = ctx;
	bool any = false;
	uint32_t last = 0;

	if (!take(rd, '[')) {
		return bad(rd, "an array was expected");
	}

	if (take(rd, ']')) {
		return RR_OK;
	}

	do {
		uint64_t lower = 0;
		uint64_t count = 0;
		rr_status_t st = take(rd, '[') ? read_u64(rd, &lower) : bad(rd, "a bucket was expected");

		if (st == RR_OK) {
			st = take(rd, ',') ? read_u64(rd, &count) : bad(rd, "a comma was expected");
		}

		if (st == RR_OK && !take(rd, ']')) {
			st = bad(rd, "the end of the bucket was expected");
		}

		if (st != RR_OK) {
			return st;
		}

		uint32_t i = lower < BENCH_HIST_TOP ? bench_hist_index(lower) : 0;

		if (lower >= BENCH_HIST_TOP || bench_hist_lower(i) != lower) {
			return bad(rd, "a bucket starts at no bucket bound");
		}

		if (any && i <= last) {
			return bad(rd, "the buckets do not rise");
		}

		if (count == 0) {
			return bad(rd, "a bucket holds no value");
		}

		h->buckets[i] = count;
		last = i;
		any = true;
	} while (take(rd, ','));

	return take(rd, ']') ? RR_OK : bad(rd, "a comma or the end of the array was expected");
}

/* The buckets and the overflow hold count values; min and max lie where they do. */
static rr_status_t check_latency(const reader_t *rd, const bench_hist_t *h)
{
	uint64_t in_buckets = 0;
	int low = -1;
	int high = -1;

	for (uint32_t i = 0; i < BENCH_HIST_BUCKETS; i++) {
		if (h->buckets[i] == 0) {
			continue;
		}

		if (in_buckets > UINT64_MAX - h->buckets[i]) {
			return bad(rd, "the latency buckets hold too many values");
		}

		in_buckets += h->buckets[i];
		low = low < 0 ? (int) i : low;
		high = (int) i;
	}

	if (in_buckets > UINT64_MAX - h->overflow || in_buckets + h->overflow != h->count) {
		return bad(rd, "the latency buckets and overflow do not add up to count");
	}

	if (h->count == 0) {
		return h->min == 0 && h->max == 0 && h->sum == 0
		           ? RR_OK
				   : bad(rd, "latency values without a count");
	}

	bool min_ok = low < 0 ? h->min >= BENCH_HIST_TOP
	                      : h->min < BENCH_HIST_TOP && bench_hist_index(h->min) == (uint32_t) low;
	bool max_ok = h->overflow > 0
	                  ? h->max >= BENCH_HIST_TOP
	                  : h->max < BENCH_HIST_TOP && bench_hist_index(h->max) == (uint32_t) high;

	return min_ok && max_ok && h->min <= h->max
	           ? RR_OK
			   : bad(rd, "the latency min or max lies outside its bucket");
}

static rr_status_t read_latency(reader_t *rd, void *ctx)
{
	bench_hist_t *h = ctx;
	field_t f[] = {u64("count", &h->count),       u64("min", &h->min),
	               u64("max", &h->max),           u64("sum", &h->sum),
	               u64("overflow", &h->overflow), sub("buckets", read_buckets, h)};
	rr_status_t st = read_object(rd, f, sizeof(f) / sizeof(f[0]));

	return st == RR_OK ? check_latency(rd, h) : st;
}

static rr_status_t read_budget(reader_t *rd)
{
	char key[KEY_MAX];
	char limit[sizeof(((bench_budget_t *) NULL)->text)];
	uint64_t count = 0;
	bool pass = false;
	field_t f[] = {str("key", key, sizeof(key)), str("limit", limit, sizeof(limit)),
	               u64("count", &count), flag("pass", &pass)};

	return read_object(rd, f, sizeof(f) / sizeof(f[0]));
}

static rr_status_t read_budgets(reader_t *rd, void *ctx)
{
	RR_UNUSED(ctx);

	if (!take(rd, '[')) {
		return bad(rd, "an array was expected");
	}

	if (take(rd, ']')) {
		return RR_OK;
	}

	size_t n = 0;

	do {
		if (++n > BENCH_BUDGETS_MAX) {
			return bad(rd, "too many budgets");
		}

		rr_status_t st = read_budget(rd);

		if (st != RR_OK) {
			return st;
		}
	} while (take(rd, ','));

	return take(rd, ']') ? RR_OK : bad(rd, "a comma or the end of the array was expected");
}

static rr_status_t wrong_format(const reader_t *rd, uint64_t format)
{
	fprintf(stderr, "rr_bench: run record format %" PRIu64 ", expected %u (%s)\n", format,
	        BENCH_RECORD_FORMAT, rd->path);
	return RR_ERR_CORRUPT;
}

static rr_status_t read_record(reader_t *rd, bench_record_t *out)
{
	uint64_t format = 0;
	field_t f[] = {u64("format", &format),
	               str("tool", out->tool, sizeof(out->tool)),
	               str("git", out->git, sizeof(out->git)),
	               flag("git_dirty", &out->git_dirty),
	               str("command", out->command, sizeof(out->command)),
	               str("args", out->args, sizeof(out->args)),
	               u64("merged", &out->merged),
	               str("platform", out->platform, sizeof(out->platform)),
	               str("release", out->release, sizeof(out->release)),
	               str("machine", out->machine, sizeof(out->machine)),
	               str("compiler", out->compiler, sizeof(out->compiler)),
	               str("build", out->build, sizeof(out->build)),
	               flag("sanitizers", &out->sanitizers),
	               flag("fsync_valid", &out->fsync_valid),
	               flag("durable", &out->durable),
	               sub("counts", read_counts, &out->report),
	               sub("timings_us", read_timings, &out->report),
	               sub("replicate", read_replicate, &out->report.repl),
	               sub("connect", read_connect, &out->report.conn),
	               sub("publish", read_publish, &out->report.pub),
	               sub("consume", read_consume, &out->report),
	               sub("latency_us", read_latency, &out->report.latency),
	               sub("budgets", read_budgets, NULL)};

	/* Another format may have other keys: name the format before they are refused. */
	skip_space(rd);

	const char *head = "{\"format\":";
	size_t head_len = strlen(head);

	if ((size_t) (rd->end - rd->p) > head_len && memcmp(rd->p, head, head_len) == 0) {
		reader_t peek = *rd;

		peek.p += head_len;

		if (read_u64(&peek, &format) == RR_OK && format != BENCH_RECORD_FORMAT) {
			return wrong_format(rd, format);
		}
	}

	rr_status_t st = read_object(rd, f, sizeof(f) / sizeof(f[0]));

	if (st != RR_OK) {
		return st;
	}

	if (format != BENCH_RECORD_FORMAT) {
		return wrong_format(rd, format);
	}

	if (out->merged == 0) {
		return bad(rd, "merged is 0");
	}

	st = check_consume(rd, &out->report);

	if (st != RR_OK) {
		return st;
	}

	skip_space(rd);
	return rd->p == rd->end ? RR_OK : bad(rd, "bytes after the record");
}

rr_status_t bench_record_load(const char *path, bench_record_t *out)
{
	char *text = NULL;
	rr_file_t file = {.fd = -1};
	uint64_t size = 0;
	size_t got = 0;
	rr_status_t st = rr_file_open(path, RR_FILE_READ, &file);

	if (st != RR_OK) {
		fprintf(stderr, "rr_bench: cannot open the run record, status %d (%s)\n", (int) st, path);
		return st;
	}

	st = rr_file_size(&file, &size);

	if (st == RR_OK && size > BENCH_RECORD_MAX) {
		fprintf(stderr, "rr_bench: the run record has %" PRIu64 " bytes, at most %u (%s)\n", size,
		        BENCH_RECORD_MAX, path);
		st = RR_ERR_LIMIT;
	}

	if (st == RR_OK) {
		text = rr_alloc(RR_MEM_MISC, size == 0 ? 1u : (size_t) size);
		st = text == NULL ? RR_ERR_NOMEM : RR_OK;
	}

	if (st == RR_OK) {
		st = rr_file_pread(&file, text, (size_t) size, 0, &got);
	}

	rr_file_close(&file);

	if (st == RR_OK) {
		reader_t rd = {.start = text, .p = text, .end = text + got, .path = path};

		memset(out, 0, sizeof(*out));
		st = read_record(&rd, out);
	}

	rr_free(text);
	return st;
}
