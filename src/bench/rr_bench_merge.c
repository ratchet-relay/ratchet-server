/* SPDX-License-Identifier: AGPL-3.0-only */

#include <inttypes.h>
#include <string.h>

#include "rr_bench.h"

static rr_status_t refuse(FILE *err, const char *key, const char *a, const char *b)
{
	fprintf(err, "rr_bench: cannot merge runs of another %s (%s, %s)\n", key, a, b);
	return RR_ERR_INVALID;
}

static const char *yes_no(bool v)
{
	return v ? "true" : "false";
}

rr_status_t bench_merge_check(const bench_record_t *first, const bench_record_t *next, FILE *err)
{
	static const struct {
		const char *key;
		size_t offset;
	} same[] = {{"command", offsetof(bench_record_t, command)},
	            {"git", offsetof(bench_record_t, git)},
	            {"build", offsetof(bench_record_t, build)},
	            {"compiler", offsetof(bench_record_t, compiler)},
	            {"platform", offsetof(bench_record_t, platform)},
	            {"machine", offsetof(bench_record_t, machine)}};

	for (size_t i = 0; i < sizeof(same) / sizeof(same[0]); i++) {
		const char *a = (const char *) first + same[i].offset;
		const char *b = (const char *) next + same[i].offset;

		if (strcmp(a, b) != 0) {
			return refuse(err, same[i].key, a, b);
		}
	}

	if (first->git_dirty != next->git_dirty) {
		return refuse(err, "git_dirty", yes_no(first->git_dirty), yes_no(next->git_dirty));
	}

	if (first->sanitizers != next->sanitizers) {
		return refuse(err, "sanitizers", yes_no(first->sanitizers), yes_no(next->sanitizers));
	}

	if (first->durable != next->durable) {
		return refuse(err, "durable", yes_no(first->durable), yes_no(next->durable));
	}

	/* One replicate process is the whole cluster: there is nothing to add up. */
	if (strcmp(next->command, "replicate") == 0) {
		fprintf(err, "rr_bench: cannot merge replicate runs\n");
		return RR_ERR_INVALID;
	}

	const bench_pub_report_t *pa = &first->report.pub;
	const bench_pub_report_t *pb = &next->report.pub;

	/* Latencies of requests of another shape do not add up to one. */
	if (pa->batch != pb->batch || pa->txn != pb->txn || pa->ack_none != pb->ack_none ||
	    pa->message_size != pb->message_size) {
		fprintf(err,
		        "rr_bench: cannot merge publish runs of another batch, txn, ack_none or "
		        "message_size (%" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 ", %" PRIu64
		        " %" PRIu64 " %" PRIu64 " %" PRIu64 ")\n",
		        pa->batch, pa->txn, pa->ack_none, pa->message_size, pb->batch, pb->txn,
		        pb->ack_none, pb->message_size);
		return RR_ERR_INVALID;
	}

	if (next->report.latency.overflow > 0) {
		fprintf(err,
		        "rr_bench: cannot merge a run with a latency overflow (%" PRIu64
		        " transactions at %" PRIu64 " us or more)\n",
		        next->report.latency.overflow, (uint64_t) BENCH_HIST_TOP);
		return RR_ERR_INVALID;
	}

	return RR_OK;
}

static bool add_to(uint64_t *a, uint64_t b)
{
	if (*a > UINT64_MAX - b) {
		return false;
	}

	*a += b;
	return true;
}

rr_status_t bench_merge_add(bench_record_t *acc, const bench_record_t *next)
{
	static bench_report_t sum;
	const bench_report_t *b = &next->report;
	uint64_t merged = acc->merged;

	sum = acc->report;

	bool fits =
	    add_to(&merged, next->merged) && add_to(&sum.messages, b->messages) &&
	    add_to(&sum.transactions, b->transactions) && add_to(&sum.user_us, b->user_us) &&
	    add_to(&sum.sys_us, b->sys_us) && add_to(&sum.allocs, b->allocs) &&
	    add_to(&sum.alloc_bytes, b->alloc_bytes) && add_to(&sum.io.read_calls, b->io.read_calls) &&
	    add_to(&sum.io.read_bytes, b->io.read_bytes) &&
	    add_to(&sum.io.write_calls, b->io.write_calls) &&
	    add_to(&sum.io.write_bytes, b->io.write_bytes) &&
	    add_to(&sum.io.sync_calls, b->io.sync_calls) &&
	    add_to(&sum.conn.connections, b->conn.connections) &&
	    add_to(&sum.conn.attempts, b->conn.attempts) && add_to(&sum.conn.errors, b->conn.errors) &&
	    add_to(&sum.conn.held, b->conn.held) && add_to(&sum.pub.connections, b->pub.connections) &&
	    add_to(&sum.pub.requests, b->pub.requests) && add_to(&sum.pub.errors, b->pub.errors) &&
	    add_to(&sum.pub.conflicts, b->pub.conflicts) &&
	    add_to(&sum.pub.redirects, b->pub.redirects) &&
	    add_to(&sum.pub.window_full, b->pub.window_full) &&
	    bench_hist_add(&sum.latency, &b->latency) == RR_OK;

	if (!fits) {
		return RR_ERR_LIMIT;
	}

	/* The runs went on at the same time. */
	sum.elapsed_us = b->elapsed_us > sum.elapsed_us ? b->elapsed_us : sum.elapsed_us;
	sum.pub.drain_us = b->pub.drain_us > sum.pub.drain_us ? b->pub.drain_us : sum.pub.drain_us;
	acc->report = sum;
	acc->merged = merged;
	return RR_OK;
}
