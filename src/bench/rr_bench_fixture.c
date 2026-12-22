/* SPDX-License-Identifier: AGPL-3.0-only */

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/core/limits.h"
#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/format/txn_payload.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/server/server.h"
#include "rr_bench.h"

/* Bytes of transactions that are proposed and not applied yet. */
#define INFLIGHT_BYTES (64u * 1024u * 1024u)

void bench_fixture_defaults(bench_fixture_t *f)
{
	static rr_config_t cfg;

	rr_config_defaults(&cfg);
	memset(f, 0, sizeof(*f));
	f->seed = 1;
	f->data_bytes = 1ull << 30;
	f->segment_bytes = cfg.topic_defaults.segment_bytes;
	f->message_bytes = 1024;
	f->partitions = cfg.topic_defaults.partitions;
	f->batch = 100;
	f->encryption = true;
}

static rr_status_t bad(const char *option, uint64_t value, uint64_t min, uint64_t max)
{
	if (max == UINT64_MAX) {
		fprintf(stderr, "rr_bench: --%s must be at least %" PRIu64 " (--%s = %" PRIu64 ")\n",
		        option, min, option, value);
	} else {
		fprintf(stderr,
		        "rr_bench: --%s must be between %" PRIu64 " and %" PRIu64 " (--%s = %" PRIu64 ")\n",
		        option, min, max, option, value);
	}

	return RR_ERR_INVALID;
}

rr_status_t bench_fixture_check(const bench_fixture_t *f)
{
	if (f->message_bytes == 0 || f->message_bytes > RR_MESSAGE_HARD_MAX_BYTES) {
		return bad("message-size", f->message_bytes, 1, RR_MESSAGE_HARD_MAX_BYTES);
	}

	if (f->data_bytes < f->message_bytes) {
		return bad("data-size", f->data_bytes, f->message_bytes, UINT64_MAX);
	}

	if (f->partitions == 0 || f->partitions > RR_TOPIC_PARTITIONS_MAX) {
		return bad("partitions", f->partitions, 1, RR_TOPIC_PARTITIONS_MAX);
	}

	if (f->segment_bytes < RR_SEGMENT_BYTES_MIN) {
		return bad("segment-size", f->segment_bytes, RR_SEGMENT_BYTES_MIN, UINT64_MAX);
	}

	if (f->batch == 0 || f->batch > RR_TXN_MESSAGES_HARD_MAX) {
		return bad("batch", f->batch, 1, RR_TXN_MESSAGES_HARD_MAX);
	}

	return RR_OK;
}

rr_status_t bench_fixture_config(const char *dir, bool encryption, rr_config_t *cfg)
{
	rr_global_config_t *g = &cfg->global;

	rr_config_defaults(cfg);
	g->encryption_enabled = encryption;
	cfg->topic_defaults.encryption_enabled = encryption;

	g->txlog_retain_bytes = 1ull << 40;

	rr_status_t st = bench_join(g->txlog_dir, sizeof(g->txlog_dir), dir, "txlog");

	if (st == RR_OK) {
		st = bench_join(g->data_dir, sizeof(g->data_dir), dir, "topics");
	}

	if (st == RR_OK && encryption) {
		st = bench_join(g->kek_path, sizeof(g->kek_path), dir, "kek.key");
	}

	return st;
}

uint64_t bench_fixture_messages(const bench_fixture_t *f)
{
	return f->data_bytes / f->message_bytes;
}

static rr_status_t wait_applied(rr_server_t *srv, uint64_t index)
{
	while (rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID) < index) {
		rr_status_t st = rr_server_tick(srv);

		if (st != RR_OK) {
			return st;
		}

		if (rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID) < index) {
			rr_clock_sleep_ms(1);
		}
	}

	return RR_OK;
}

/* A stop does not wait for a store that is behind: the segment files must be whole before it. */
static rr_status_t wait_written(rr_server_t *srv, uint64_t index)
{
	while (rr_server_written_index(srv, RR_GROUP_DEFAULT_ID) < index) {
		rr_status_t st = rr_server_tick(srv);

		if (st != RR_OK) {
			return st;
		}

		if (rr_server_written_index(srv, RR_GROUP_DEFAULT_ID) < index) {
			rr_clock_sleep_ms(1);
		}
	}

	return RR_OK;
}

static rr_status_t create_topic(rr_server_t *srv, const bench_fixture_t *f, uint32_t *topic_id)
{
	rr_server_topic_spec_t spec = {.name = BENCH_FIXTURE_TOPIC,
	                               .partition_count = f->partitions,
	                               .segment_bytes = f->segment_bytes,
	                               .max_message_bytes = RR_MESSAGE_HARD_MAX_BYTES,
	                               .retention_ms = RR_SERVER_RETENTION_FOREVER};
	uint64_t index = 0;
	rr_status_t st = rr_server_topic_create(srv, &spec, topic_id, &index);

	while (st == RR_OK && !rr_server_topic_settled(srv, index, *topic_id)) {
		st = rr_server_tick(srv);
		rr_clock_sleep_ms(1);
	}

	return st;
}

/* Propose p. A full request pool answers NOMEM: wait for what is in flight, then try once more. */
static rr_status_t commit_one(rr_server_t *srv, const rr_txn_payload_t *p, uint64_t *index)
{
	rr_status_t st = rr_server_commit(srv, RR_GROUP_DEFAULT_ID, p, index);

	if (st != RR_ERR_NOMEM) {
		return st;
	}

	st = wait_applied(srv, *index);

	return st != RR_OK ? st : rr_server_commit(srv, RR_GROUP_DEFAULT_ID, p, index);
}

static rr_status_t commit_all(rr_server_t *srv, const bench_fixture_t *f, uint32_t topic_id,
                              uint32_t batch)
{
	uint64_t total = bench_fixture_messages(f);
	uint64_t txn_bytes = (uint64_t) batch * ((uint64_t) f->message_bytes + BENCH_MESSAGE_OVERHEAD);
	uint64_t inflight = INFLIGHT_BYTES / txn_bytes;
	uint64_t index = 0;
	rr_txn_msg_t *msgs = rr_zalloc(RR_MEM_MISC, batch, sizeof(*msgs));
	uint8_t *values = rr_alloc(RR_MEM_MISC, (size_t) batch * f->message_bytes);
	rr_status_t st = msgs == NULL || values == NULL ? RR_ERR_NOMEM : RR_OK;

	for (uint64_t done = 0; st == RR_OK && done < total;) {
		uint32_t n = total - done < batch ? (uint32_t) (total - done) : batch;
		rr_txn_payload_t p = {.producer_id = 1, .txn_seq = done + 1u, .msgs = msgs, .msg_count = n};

		for (uint32_t i = 0; i < n; i++) {
			uint8_t *value = values + (size_t) i * f->message_bytes;

			bench_data_id(f->seed, done + i, msgs[i].rec.idem_key);
			bench_data_value(f->seed, done + i, value, f->message_bytes);
			msgs[i].topic_id = topic_id;
			msgs[i].rec.value = value;
			msgs[i].rec.value_len = f->message_bytes;
		}

		st = commit_one(srv, &p, &index);
		done += n;

		if (st == RR_OK && index > inflight) {
			st = wait_applied(srv, index - inflight);
		}
	}

	if (st == RR_OK) {
		st = wait_applied(srv, index);
	}

	if (st == RR_OK) {
		st = wait_written(srv, index);
	}

	rr_free(values);
	rr_free(msgs);
	return st;
}

rr_status_t bench_fixture_build(const bench_fixture_t *f)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	uint32_t topic_id = 0;
	const char *step = "check the folder";
	rr_status_t st = bench_fixture_config(f->dir, f->encryption, &cfg);

	if (st == RR_OK) {
		st = bench_make_dir(f->dir);
	}

	if (st == RR_ERR_EXISTS) {
		fprintf(stderr, "rr_bench: the folder is not empty (--dir = %s)\n", f->dir);
		return st;
	}

	if (st == RR_OK && f->encryption) {
		step = "make the key file";
		st = rr_crypto_create_kek(cfg.global.kek_path);
	}

	if (st == RR_OK) {
		step = "start the server";
		st = rr_server_create(&cfg, &srv);
	}

	if (st == RR_OK) {
		step = "create the topic";
		st = create_topic(srv, f, &topic_id);
	}

	uint32_t batch = bench_txn_batch(f->message_bytes, f->batch, cfg.global.txn_max_bytes);

	if (st == RR_OK) {
		step = "commit the messages";
		st = commit_all(srv, f, topic_id, batch);
	}

	rr_server_destroy(srv);

	if (st == RR_OK) {
		step = "write the manifest";
		bench_manifest_t m = {.f = *f, .topic_id = topic_id, .messages = bench_fixture_messages(f)};

		m.f.batch = batch;
		st = bench_manifest_write(&m);
	}

	if (st != RR_OK) {
		fprintf(stderr, "rr_bench: cannot %s, status %d (--dir = %s)\n", step, (int) st, f->dir);
	}

	return st;
}
