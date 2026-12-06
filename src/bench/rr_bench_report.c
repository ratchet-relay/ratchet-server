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

static void count_line(FILE *out, const char *label, uint64_t v, uint64_t messages)
{
	fprintf(out, "  %-12s %14" PRIu64 "   %12.2f / msg\n", label, v,
	        messages == 0 ? 0.0 : (double) v / (double) messages);
}

static void time_line(FILE *out, const char *label, uint64_t us, uint64_t messages)
{
	fprintf(out, "  %-12s %12.3f s   %12.3f us / msg   (timing)\n", label, (double) us / 1e6,
	        messages == 0 ? 0.0 : (double) us / (double) messages);
}

void bench_report_print(FILE *out, const char *name, const bench_report_t *r)
{
	uint64_t n = r->messages;

	fprintf(out, "%s: %" PRIu64 " messages in %" PRIu64 " transactions\n", name, n,
	        r->transactions);
	time_line(out, "elapsed", r->elapsed_us, n);
	time_line(out, "cpu user", r->user_us, n);
	time_line(out, "cpu sys", r->sys_us, n);
	count_line(out, "allocs", r->allocs, n);
	count_line(out, "alloc bytes", r->alloc_bytes, n);
	count_line(out, "reads", r->io.read_calls, n);
	count_line(out, "read bytes", r->io.read_bytes, n);
	count_line(out, "writes", r->io.write_calls, n);
	count_line(out, "write bytes", r->io.write_bytes, n);
	count_line(out, "syncs", r->io.sync_calls, n);
}
