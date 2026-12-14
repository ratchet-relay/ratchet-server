/* SPDX-License-Identifier: AGPL-3.0-only */

#include <inttypes.h>

#include "ratchet/platform/clock.h"
#include "rr_bench.h"

rr_status_t bench_sample_take(bench_sample_t *s)
{
	rr_mem_get_total_stats(&s->mem);
	rr_io_stats_get(&s->io);

	rr_status_t st = rr_clock_cpu_us(&s->user_us, &s->sys_us);

	return st == RR_OK ? rr_clock_monotonic_us(&s->mono_us) : st;
}

void bench_report_add(bench_report_t *r, const bench_sample_t *before, const bench_sample_t *after)
{
	r->elapsed_us += after->mono_us - before->mono_us;
	r->user_us += after->user_us - before->user_us;
	r->sys_us += after->sys_us - before->sys_us;
	r->allocs += after->mem.alloc_calls - before->mem.alloc_calls;
	r->alloc_bytes += after->mem.bytes_allocated_total - before->mem.bytes_allocated_total;
	r->io.read_calls += after->io.read_calls - before->io.read_calls;
	r->io.read_bytes += after->io.read_bytes - before->io.read_bytes;
	r->io.write_calls += after->io.write_calls - before->io.write_calls;
	r->io.write_bytes += after->io.write_bytes - before->io.write_bytes;
	r->io.sync_calls += after->io.sync_calls - before->io.sync_calls;
}

static void count_line(FILE *out, const char *label, uint64_t v, uint64_t n, const char *unit)
{
	fprintf(out, "  %-12s %14" PRIu64 "   %12.2f / %s\n", label, v,
	        n == 0 ? 0.0 : (double) v / (double) n, unit);
}

static void time_line(FILE *out, const char *label, uint64_t us, uint64_t n, const char *unit)
{
	fprintf(out, "  %-12s %12.3f s   %12.3f us / %s   (timing)\n", label, (double) us / 1e6,
	        n == 0 ? 0.0 : (double) us / (double) n, unit);
}

static void latency_lines(FILE *out, const bench_hist_t *h, const char *what)
{
	static const struct {
		const char *label;
		uint32_t ppm;
	} at[] = {{"p50", 500000u},
	          {"p90", 900000u},
	          {"p99", 990000u},
	          {"p99.9", 999000u},
	          {"p99.99", 999900u}};

	if (h->count == 0) {
		return;
	}

	fprintf(out, "  latency of %" PRIu64 " %s, in us (timing):\n", h->count, what);
	fprintf(out, "  %-12s %14" PRIu64 "\n", "min", h->min);
	fprintf(out, "  %-12s %14.1f\n", "mean", (double) h->sum / (double) h->count);

	for (size_t i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
		fprintf(out, "  %-12s %14" PRIu64 "\n", at[i].label, bench_hist_percentile(h, at[i].ppm));
	}

	fprintf(out, "  %-12s %14" PRIu64 "\n", "max", h->max);

	if (h->overflow > 0) {
		fprintf(out, "  %-12s %14" PRIu64 " at %" PRIu64 " us or more, in no bucket\n", "overflow",
		        h->overflow, (uint64_t) BENCH_HIST_TOP);
	}
}

/* Every count is of the process, librr_client's allocations included. */
static void connect_print(FILE *out, const char *name, const bench_report_t *r)
{
	const bench_conn_report_t *p = &r->conn;
	uint64_t n = r->messages;

	fprintf(out, "%s: %" PRIu64 " connects over %" PRIu64 " threads, %" PRIu64 " failed", name,
	        p->attempts, p->connections, p->errors);

	if (p->held > 0) {
		fprintf(out, ", %" PRIu64 " held open together", p->held);
	}

	fprintf(out, "\n");
	time_line(out, "elapsed", r->elapsed_us, n, "conn");
	time_line(out, "cpu user", r->user_us, n, "conn");
	time_line(out, "cpu sys", r->sys_us, n, "conn");
	count_line(out, "allocs", r->allocs, n, "conn");
	count_line(out, "alloc bytes", r->alloc_bytes, n, "conn");

	if (r->elapsed_us > 0) {
		fprintf(out, "  %-12s %14.1f connects / s (timing)\n", "rate",
		        (double) n * 1e6 / (double) r->elapsed_us);
	}

	latency_lines(out, &r->latency, "connects");
}

static void check_line(FILE *out, const char *label, uint64_t v, const char *what)
{
	fprintf(out, "  %-12s %14" PRIu64 " %s\n", label, v, what);
}

/* Every count is of the process, librr_client's allocations included. */
static void consume_print(FILE *out, const char *name, const bench_report_t *r)
{
	const bench_cons_report_t *p = &r->cons;
	uint64_t n = r->messages;

	fprintf(out,
	        "%s: %" PRIu64 " messages in %" PRIu64 " batches over %" PRIu64 " consumers, %" PRIu64
	        " backlog (not timed)\n",
	        name, n, p->batches, p->connections, p->backlog);
	time_line(out, "elapsed", r->elapsed_us, n, "msg");
	time_line(out, "cpu user", r->user_us, n, "msg");
	time_line(out, "cpu sys", r->sys_us, n, "msg");
	count_line(out, "allocs", r->allocs, n, "msg");
	count_line(out, "alloc bytes", r->alloc_bytes, n, "msg");
	count_line(out, "value bytes", p->value_bytes, n, "msg");
	count_line(out, "acks", p->acks, n, "msg");

	if (r->elapsed_us > 0) {
		fprintf(out, "  %-12s %14.1f messages / s (timing)\n", "rate",
		        (double) n * 1e6 / (double) r->elapsed_us);
	}

	latency_lines(out, &r->latency, "messages from commit");
	latency_lines(out, &r->e2e, "messages from the planned send");
	check_line(out, "sources", p->sources, "publish connections, the most of one consumer");
	check_line(out, "redelivered", p->redelivered, "messages flagged as sent before");
	check_line(out, "topic gaps", p->topic_gaps, "topic sequences skipped");
	check_line(out, "topic repeat", p->topic_repeats, "messages at or below the sequence before");
	check_line(out, "time back", p->time_back, "messages committed before the one before");
	check_line(out, "txn breaks", p->txn_breaks, "transactions that overlap");
	check_line(out, "foreign", p->foreign, "values without a sound publish header");
	check_line(out, "source gaps", p->source_gaps, "publish sequences skipped");
	check_line(out, "source back", p->source_back, "messages at or below their publish sequence");
	check_line(out, "sources full", p->sources_full, "messages beyond the source table");
	check_line(out, "ended", p->ended, "subscriptions the server ended");
	check_line(out, "lost", p->lost, "consumer connections that failed");
	check_line(out, "stalls", p->stalls, "consumers with no message for --idle");
}

void bench_report_print(FILE *out, const char *name, const bench_report_t *r)
{
	uint64_t n = r->messages;

	if (r->conn.connections > 0) {
		connect_print(out, name, r);
		return;
	}

	if (r->cons.connections > 0) {
		consume_print(out, name, r);
		return;
	}

	const bench_pub_report_t *pub = &r->pub;

	if (pub->connections > 0) {
		fprintf(out,
		        "%s: %" PRIu64 " messages in %" PRIu64 " requests over %" PRIu64
		        " connections, %" PRIu64 " failed\n",
		        name, n, pub->requests, pub->connections, pub->errors);
	} else {
		fprintf(out, "%s: %" PRIu64 " messages in %" PRIu64 " transactions\n", name, n,
		        r->transactions);
	}

	time_line(out, "elapsed", r->elapsed_us, n, "msg");
	time_line(out, "cpu user", r->user_us, n, "msg");
	time_line(out, "cpu sys", r->sys_us, n, "msg");
	count_line(out, "allocs", r->allocs, n, "msg");
	count_line(out, "alloc bytes", r->alloc_bytes, n, "msg");
	count_line(out, "reads", r->io.read_calls, n, "msg");
	count_line(out, "read bytes", r->io.read_bytes, n, "msg");
	count_line(out, "writes", r->io.write_calls, n, "msg");
	count_line(out, "write bytes", r->io.write_bytes, n, "msg");
	count_line(out, "syncs", r->io.sync_calls, n, "msg");
	latency_lines(out, &r->latency, pub->connections > 0 ? "requests" : "transactions");

	if (pub->connections > 0) {
		fprintf(out, "  %-12s %14" PRIu64 " messages whose id the topic already held\n",
		        "conflicts", pub->conflicts);
		fprintf(out, "  %-12s %14" PRIu64 " leader moves seen during the run\n", "redirects",
		        pub->redirects);
		fprintf(out, "  %-12s %14" PRIu64 " sends that waited for a reply (--inflight)\n",
		        "window full", pub->window_full);

		if (pub->ack_none) {
			fprintf(out, "  %-12s %14" PRIu64 " us, the longest closing publish (timing)\n",
			        "drain", pub->drain_us);
		}

		return;
	}

	const bench_repl_report_t *p = &r->repl;

	if (p->commits == 0) {
		return;
	}

	uint64_t cpu = r->user_us + r->sys_us;

	count_line(out, "frames", p->frames, n, "msg");
	count_line(out, "frame bytes", p->frame_bytes, n, "msg");
	count_line(out, "fragments", p->fragments, n, "msg");
	time_line(out, "cpu ticking", p->bench_cpu_us, n, "msg");
	time_line(out, "cpu rest", cpu > p->bench_cpu_us ? cpu - p->bench_cpu_us : 0, n, "msg");
	count_line(out, "ctx vol", p->ctx_voluntary, n, "msg");
	count_line(out, "ctx invol", p->ctx_involuntary, n, "msg");
	fprintf(out,
	        "  %-12s %12.3f ms mean, %.3f ms max over %" PRIu64
	        " transactions, propose to applied on the leader (timing)\n",
	        "commit", (double) p->commit_total_us / (double) p->commits / 1e3,
	        (double) p->commit_max_us / 1e3, p->commits);
	fprintf(out, "  %-12s %14" PRIu64 " bytes in one send queue at most (since the start)\n",
	        "queue peak", p->queue_peak);
	fprintf(out, "  %-12s %14" PRIu64 " in the process at most\n", "threads", p->threads_max);
}

void bench_report_latency(bench_report_t *r, bench_interval_t *iv, uint64_t us)
{
	bench_hist_record(&r->latency, us);

	if (iv->out != NULL) {
		bench_hist_record(&iv->hist, us);
	}
}
