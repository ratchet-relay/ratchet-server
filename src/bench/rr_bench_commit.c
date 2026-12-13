/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/limits.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/format/txn_payload.h"
#include "ratchet/platform/clock.h"
#include "ratchet/storage/txlog.h"
#include "rr_bench.h"

#define TOPIC_ID 1u
#define TERM 1u

void bench_commit_defaults(bench_commit_t *c)
{
	memset(c, 0, sizeof(*c));
	c->count = 100000;
	c->seed = 1;
	c->message_bytes = 1024;
	c->batch = 100;
	c->encryption = true;
	c->fsync = true;
}

/* Encode messages first .. first + n of the seed as the payload of one COMMIT entry. */
static rr_status_t encode(const bench_commit_t *c, uint64_t first, uint32_t n, rr_txn_msg_t *msgs,
                          uint8_t *values, uint8_t *out, size_t cap, size_t *len)
{
	for (uint32_t i = 0; i < n; i++) {
		uint8_t *value = values + (size_t) i * c->message_bytes;

		memset(&msgs[i], 0, sizeof(msgs[i]));
		bench_data_id(c->seed, first + i, msgs[i].rec.idem_key);
		bench_data_value(c->seed, first + i, value, c->message_bytes);
		msgs[i].topic_id = TOPIC_ID;
		msgs[i].rec.value = value;
		msgs[i].rec.value_len = c->message_bytes;
	}

	rr_txn_payload_t p = {.producer_id = 1,
	                      .txn_seq = first + 1u,
	                      .commit_ts_us = first + 1u,
	                      .msgs = msgs,
	                      .msg_count = n};

	return rr_txn_payload_encode(&p, out, cap, len);
}

static rr_status_t append_one(rr_txlog_t *log, const bench_commit_t *c, const uint8_t *payload,
                              size_t len, bench_report_t *r, bench_interval_t *iv)
{
	rr_txlog_entry_t e = {.term = TERM,
	                      .kind = RR_TXLOG_COMMIT,
	                      .group_id = RR_GROUP_DEFAULT_ID,
	                      .payload = payload,
	                      .payload_len = (uint32_t) len};
	bench_sample_t before;
	bench_sample_t after;
	uint64_t index = 0;
	rr_status_t st = bench_sample_take(&before);

	if (st == RR_OK) {
		st = rr_txlog_append(log, &e, 1, &index);
	}

	if (st == RR_OK && c->fsync) {
		st = rr_txlog_sync(log);
	}

	if (st == RR_OK) {
		st = bench_sample_take(&after);
	}

	if (st == RR_OK) {
		bench_report_add(r, &before, &after);
		bench_report_latency(r, iv, after.mono_us - before.mono_us);
		bench_interval_tick(iv, after.mono_us);
	}

	return st;
}

rr_status_t bench_commit_run(const bench_commit_t *c, bench_report_t *r)
{
	static rr_config_t cfg;
	static bench_interval_t iv;
	char path[RR_PATH_MAX];
	uint8_t kek[RR_KEY_BYTES];
	rr_txlog_t *log = NULL;

	rr_config_defaults(&cfg);
	memset(r, 0, sizeof(*r));

	uint32_t batch = bench_txn_batch(c->message_bytes, c->batch, cfg.global.txn_max_bytes);
	size_t cap = RR_TXN_PAYLOAD_FIXED_BYTES +
	             (size_t) batch * ((size_t) c->message_bytes + BENCH_MESSAGE_OVERHEAD);
	rr_txn_msg_t *msgs = rr_zalloc(RR_MEM_MISC, batch, sizeof(*msgs));
	uint8_t *values = rr_alloc(RR_MEM_MISC, (size_t) batch * c->message_bytes);
	uint8_t *payload = rr_alloc(RR_MEM_MISC, cap);
	rr_status_t st = msgs == NULL || values == NULL || payload == NULL ? RR_ERR_NOMEM : RR_OK;

	if (st == RR_OK) {
		st = bench_make_dir(c->dir);
	}

	if (st == RR_OK) {
		st = bench_join(path, sizeof(path), c->dir, "txlog");
	}

	if (st == RR_OK && c->encryption) {
		st = rr_crypto_random(kek, sizeof(kek));
	}

	if (st == RR_OK) {
		rr_txlog_config_t lc = {.dir = path,
		                        .group_id = RR_GROUP_DEFAULT_ID,
		                        .file_bytes = cfg.global.txlog_file_bytes,
		                        .kek = c->encryption ? kek : NULL};

		st = rr_txlog_open(&lc, &log);
	}

	uint64_t now = 0;

	if (st == RR_OK) {
		st = rr_clock_monotonic_us(&now);
		bench_interval_start(&iv, c->interval_out, c->interval_us, now);
	}

	for (uint64_t done = 0; st == RR_OK && done < c->count;) {
		uint32_t n = c->count - done < batch ? (uint32_t) (c->count - done) : batch;
		size_t len = 0;

		st = encode(c, done, n, msgs, values, payload, cap, &len);

		if (st == RR_OK) {
			st = append_one(log, c, payload, len, r, &iv);
		}

		done += n;
		r->messages += n;
		r->transactions++;
	}

	if (st == RR_OK) {
		st = rr_clock_monotonic_us(&now);
		bench_interval_end(&iv, now);
	}

	rr_txlog_close(log);
	rr_crypto_cleanse(kek, sizeof(kek));
	rr_free(payload);
	rr_free(values);
	rr_free(msgs);
	return st;
}
