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
	    pa->message_size != pb->message_size || pa->library != pb->library) {
		fprintf(err,
		        "rr_bench: cannot merge publish runs of another batch, txn, ack_none, "
		        "message_size or client (%" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64
		        " %s, %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %s)\n",
		        pa->batch, pa->txn, pa->ack_none, pa->message_size,
		        pa->library != 0 ? "library" : "frames", pb->batch, pb->txn, pb->ack_none,
		        pb->message_size, pb->library != 0 ? "library" : "frames");
		return RR_ERR_INVALID;
	}

	const bench_cons_report_t *ca = &first->report.cons;
	const bench_cons_report_t *cb = &next->report.cons;

	/* Latencies of consumers that ask for other batches do not add up to one. */
	if (ca->ack_every != cb->ack_every || ca->batch_max != cb->batch_max ||
	    ca->batch_bytes != cb->batch_bytes) {
		fprintf(err,
		        "rr_bench: cannot merge consume runs of another ack_every, batch_max or "
		        "batch_bytes (%" PRIu64 " %" PRIu64 " %" PRIu64 ", %" PRIu64 " %" PRIu64 " %" PRIu64
		        ")\n",
		        ca->ack_every, ca->batch_max, ca->batch_bytes, cb->ack_every, cb->batch_max,
		        cb->batch_bytes);
		return RR_ERR_INVALID;
	}

	if (next->report.latency.overflow > 0 || next->report.e2e.overflow > 0) {
		fprintf(err,
		        "rr_bench: cannot merge a run with a latency overflow (%" PRIu64
		        " values at %" PRIu64 " us or more)\n",
		        next->report.latency.overflow + next->report.e2e.overflow,
		        (uint64_t) BENCH_HIST_TOP);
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
	    add_to(&sum.cons.connections, b->cons.connections) &&
	    add_to(&sum.cons.batches, b->cons.batches) && add_to(&sum.cons.acks, b->cons.acks) &&
	    add_to(&sum.cons.value_bytes, b->cons.value_bytes) &&
	    add_to(&sum.cons.backlog, b->cons.backlog) &&
	    add_to(&sum.cons.redelivered, b->cons.redelivered) &&
	    add_to(&sum.cons.topic_gaps, b->cons.topic_gaps) &&
	    add_to(&sum.cons.topic_repeats, b->cons.topic_repeats) &&
	    add_to(&sum.cons.time_back, b->cons.time_back) &&
	    add_to(&sum.cons.txn_breaks, b->cons.txn_breaks) &&
	    add_to(&sum.cons.foreign, b->cons.foreign) &&
	    add_to(&sum.cons.source_gaps, b->cons.source_gaps) &&
	    add_to(&sum.cons.source_back, b->cons.source_back) &&
	    add_to(&sum.cons.sources_full, b->cons.sources_full) &&
	    add_to(&sum.cons.ended, b->cons.ended) && add_to(&sum.cons.lost, b->cons.lost) &&
	    add_to(&sum.cons.stalls, b->cons.stalls) &&
	    bench_hist_add(&sum.latency, &b->latency) == RR_OK &&
	    bench_hist_add(&sum.e2e, &b->e2e) == RR_OK;

	if (!fits) {
		return RR_ERR_LIMIT;
	}

	/* The runs went on at the same time. */
	sum.elapsed_us = b->elapsed_us > sum.elapsed_us ? b->elapsed_us : sum.elapsed_us;
	sum.pub.drain_us = b->pub.drain_us > sum.pub.drain_us ? b->pub.drain_us : sum.pub.drain_us;
	sum.cons.sources = b->cons.sources > sum.cons.sources ? b->cons.sources : sum.cons.sources;
	acc->report = sum;
	acc->merged = merged;
	return RR_OK;
}
