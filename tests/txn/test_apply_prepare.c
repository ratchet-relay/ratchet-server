/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/drop_payload.h"
#include "ratchet/format/partition.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/format/txn_payload.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/segment.h"
#include "ratchet/txn/apply.h"

static uint8_t segment_buf[RR_SEGMENT_BUF_BYTES];

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR_NAME "test_apply_prepare.d"
#define SEG_PATH DIR_NAME "/seg.prt"
#define GROUP 3u
#define TOPIC 10u
#define ENTRY_MAX 16u
#define BUF_MAX 1024u

static const char principal[] = "spiffe://org/app/one";

/* The owner hash of the test principal. */
static const uint8_t *owner_hash(void)
{
	static uint8_t owner[RR_PRINCIPAL_HASH_BYTES];

	if (rr_principal_hash((const uint8_t *) principal, sizeof(principal) - 1, owner) != RR_OK) {
		memset(owner, 0, sizeof(owner));
	}

	return owner;
}

static uint8_t bufs[ENTRY_MAX][BUF_MAX];
static uint32_t lens[ENTRY_MAX];
static uint8_t kinds[ENTRY_MAX];
static uint32_t fail_reads;

static rr_status_t unlink_visit(const char *name, void *ctx)
{
	char path[256];

	(void) ctx;
	snprintf(path, sizeof(path), "%s/%s", DIR_NAME, name);
	return rr_file_unlink(path);
}

static void clean(void)
{
	if (rr_dir_list(DIR_NAME, unlink_visit, NULL) == RR_OK) {
		rr_dir_remove(DIR_NAME);
	}
}

static rr_segment_t *seg;

static int open_segment(void)
{
	rr_segment_config_t cfg = {0};

	clean();
	CHECK(rr_dir_create(DIR_NAME) == RR_OK);
	cfg.path = SEG_PATH;
	cfg.group_id = GROUP;
	cfg.segment_id = 0;
	cfg.partition_map_version = 1;
	CHECK(rr_segment_create(&cfg, &seg) == RR_OK);
	return 0;
}

static rr_status_t read_prepare(void *ctx, uint64_t index, uint8_t *out, size_t len)
{
	(void) ctx;

	if (fail_reads > 0) {
		fail_reads--;
		return RR_ERR_IO;
	}

	if (index >= ENTRY_MAX || kinds[index] != RR_TXLOG_PREPARE || lens[index] != len) {
		return RR_ERR_NOT_FOUND;
	}

	memcpy(out, bufs[index], len);
	return RR_OK;
}

static int make_msgs(uint8_t first_id, uint32_t n, uint8_t *values, rr_txn_msg_t *msgs)
{
	for (uint32_t i = 0; i < n; i++) {
		values[i] = (uint8_t) (first_id + i);
		memset(&msgs[i], 0, sizeof(msgs[i]));
		msgs[i].topic_id = TOPIC;
		msgs[i].rec.payload_tag = 7;
		memset(msgs[i].rec.idem_key, values[i], RR_IDEM_KEY_BYTES);
		msgs[i].rec.value = &values[i];
		msgs[i].rec.value_len = 1;
	}

	return 0;
}

/* A PREPARE entry at index with n messages whose ids start at first_id. topics: one per message. */
static int build_prepare_on(uint32_t index, uint8_t first_id, uint32_t n, const uint32_t *topics,
                            uint64_t ts)
{
	uint8_t values[4];
	rr_txn_msg_t msgs[4];
	size_t pos;
	size_t used;

	CHECK(make_msgs(first_id, n, values, msgs) == 0);

	for (uint32_t i = 0; topics != NULL && i < n; i++) {
		msgs[i].topic_id = topics[i];
	}

	pos = rr_txn_prepare_head_encode(bufs[index], n, 1, index, ts, owner_hash());
	CHECK(pos > 0);

	for (uint32_t i = 0; i < n; i++) {
		rr_put_le32(bufs[index] + pos, msgs[i].topic_id);
		pos += RR_TXN_MSG_PREFIX_BYTES;
		CHECK(rr_record_encode(&msgs[i].rec, bufs[index] + pos, BUF_MAX - pos, &used) == RR_OK);
		pos += used;
	}

	lens[index] = (uint32_t) pos;
	kinds[index] = RR_TXLOG_PREPARE;
	return 0;
}

static int build_prepare(uint32_t index, uint8_t first_id, uint32_t n, uint64_t ts)
{
	return build_prepare_on(index, first_id, n, NULL, ts);
}

static int build_direct(uint32_t index, uint8_t id, uint64_t ts)
{
	uint8_t value;
	rr_txn_msg_t msg;
	rr_txn_payload_t p = {1, index, ts, &msg, 1};
	size_t len;

	CHECK(make_msgs(id, 1, &value, &msg) == 0);
	CHECK(rr_txn_payload_encode(&p, bufs[index], BUF_MAX, &len) == RR_OK);
	lens[index] = (uint32_t) len;
	kinds[index] = RR_TXLOG_COMMIT;
	return 0;
}

static int build_decision(uint32_t index, uint8_t kind, uint32_t prepare_index, uint64_t ts)
{
	rr_txn_decision_encode(bufs[index], 1, prepare_index, ts, prepare_index);
	lens[index] = RR_TXN_DECISION_BYTES;
	kinds[index] = kind;
	return 0;
}

static rr_txlog_entry_t entry(uint32_t index)
{
	rr_txlog_entry_t e = {0};

	e.index = index;
	e.term = 1;
	e.kind = kinds[index];
	e.group_id = GROUP;
	e.payload = bufs[index];
	e.payload_len = lens[index];
	return e;
}

static rr_status_t apply_new(rr_apply_t **a, uint64_t applied)
{
	rr_apply_topic_t t = {TOPIC, 1, &seg, 1, NULL, NULL, 0};
	rr_apply_log_ops_t ops = {read_prepare, NULL};
	rr_status_t st = rr_apply_create(applied, segment_buf, a);

	if (st != RR_OK) {
		return st;
	}

	rr_apply_set_log_ops(*a, &ops);
	return rr_apply_add_topic(*a, &t);
}

static int apply_to(rr_apply_t *a, uint32_t from, uint32_t to)
{
	for (uint32_t i = from; i <= to; i++) {
		rr_txlog_entry_t e = entry(i);

		CHECK(rr_apply_entry(a, &e) == RR_OK);
	}

	return 0;
}

/* The messages in the segment, in order: id byte and commit time. */
static int read_segment(uint8_t *ids, uint64_t *tss, uint64_t *count)
{
	rr_segment_reader_t *r = NULL;
	rr_block_view_t bv;
	bool got = true;

	*count = 0;
	CHECK(rr_segment_reader_open(SEG_PATH, NULL, &r) == RR_OK);

	for (;;) {
		CHECK(rr_segment_reader_next(r, &bv, &got) == RR_OK);

		if (!got) {
			break;
		}

		size_t pos = 0;

		for (uint32_t i = 0; i < bv.hdr.record_count; i++) {
			rr_record_t rec;
			size_t used;

			CHECK(rr_record_decode(bv.records + pos, bv.records_len - pos, &rec, &used) == RR_OK);
			pos += used;
			ids[*count] = rec.value[0];
			tss[*count] = bv.hdr.base_ts_us + rec.ts_delta_us;
			CHECK(bv.hdr.base_seq + rec.seq_delta == *count + 1);
			(*count)++;
		}
	}

	rr_segment_reader_close(r);
	return 0;
}

static int build_all(void)
{
	memset(kinds, 0, sizeof(kinds));
	CHECK(build_prepare(1, 1, 2, 1000) == 0);
	CHECK(build_prepare(2, 5, 1, 2000) == 0);
	CHECK(build_direct(3, 9, 3000) == 0);
	CHECK(build_decision(4, RR_TXLOG_COMMIT, 1, 5000) == 0);
	CHECK(build_decision(5, RR_TXLOG_ABORT, 2, 6000) == 0);
	CHECK(build_decision(6, RR_TXLOG_COMMIT, 1, 7000) == 0);
	CHECK(build_decision(7, RR_TXLOG_ABORT, 1, 8000) == 0);
	return 0;
}

static int test_prepare_commit_abort(void)
{
	rr_apply_t *a = NULL;
	rr_prepared_info_t info;
	rr_txn_outcome_t outcome;
	rr_status_t st;
	uint64_t index;
	uint8_t ids[8];
	uint64_t tss[8];
	uint64_t count;

	CHECK(open_segment() == 0);
	CHECK(build_all() == 0);
	CHECK(apply_new(&a, 0) == RR_OK);

	CHECK(apply_to(a, 1, 2) == 0);
	CHECK(rr_apply_prepared_count(a) == 2);
	CHECK(rr_apply_prepared_bytes(a) == (uint64_t) lens[1] + lens[2]);
	CHECK(rr_apply_prepared_oldest(a, &index) == RR_OK && index == 1);
	CHECK(rr_segment_next_offset(seg) == 0);
	CHECK(rr_apply_topic_next_seq(a, TOPIC, &index) == RR_OK && index == 1);
	CHECK(rr_apply_prepared_find(a, 1, &info) == RR_OK);
	CHECK(info.msg_count == 2);
	CHECK(memcmp(info.owner, owner_hash(), RR_PRINCIPAL_HASH_BYTES) == 0);
	CHECK(info.prepare_ts_us == 1000);

	/* A direct commit passes the prepared messages: sequence numbers follow the commit order. */
	CHECK(apply_to(a, 3, 3) == 0);
	CHECK(rr_segment_next_offset(seg) == 1);

	CHECK(apply_to(a, 4, 4) == 0);
	CHECK(rr_apply_decision_result(a, &st) == 4 && st == RR_OK);
	CHECK(rr_apply_prepared_count(a) == 1);
	CHECK(rr_apply_prepared_oldest(a, &index) == RR_OK && index == 2);
	CHECK(rr_segment_next_offset(seg) == 3);
	CHECK(rr_apply_decided_find(a, 1, &outcome) == RR_OK && outcome == RR_TXN_OUTCOME_COMMITTED);
	CHECK(rr_apply_decided_owned_by(a, 1, (const uint8_t *) principal, sizeof(principal) - 1));
	CHECK(!rr_apply_decided_owned_by(a, 1, (const uint8_t *) "other", 5));
	CHECK(!rr_apply_decided_owned_by(a, 77, (const uint8_t *) principal, sizeof(principal) - 1));

	CHECK(apply_to(a, 5, 5) == 0);
	CHECK(rr_apply_prepared_count(a) == 0);
	CHECK(rr_apply_prepared_bytes(a) == 0);
	CHECK(rr_apply_prepared_oldest(a, &index) == RR_ERR_NOT_FOUND);
	CHECK(rr_apply_decided_find(a, 2, &outcome) == RR_OK && outcome == RR_TXN_OUTCOME_ABORTED);
	CHECK(rr_segment_next_offset(seg) == 3);

	/* A repeated commit and a conflicting abort change nothing. */
	CHECK(apply_to(a, 6, 6) == 0);
	CHECK(rr_apply_decision_result(a, &st) == 6 && st == RR_ERR_NOT_FOUND);
	CHECK(apply_to(a, 7, 7) == 0);
	CHECK(rr_apply_decision_result(a, &st) == 7 && st == RR_ERR_NOT_FOUND);
	CHECK(rr_apply_decided_find(a, 1, &outcome) == RR_OK && outcome == RR_TXN_OUTCOME_COMMITTED);
	CHECK(rr_segment_next_offset(seg) == 3);
	CHECK(rr_apply_last_commit_ts(a) == 8000);

	CHECK(rr_apply_sync(a, &index) == RR_OK);
	CHECK(read_segment(ids, tss, &count) == 0);
	CHECK(count == 3);
	CHECK(ids[0] == 9 && tss[0] == 3000);
	CHECK(ids[1] == 1 && tss[1] == 5000);
	CHECK(ids[2] == 2 && tss[2] == 5000);

	rr_apply_destroy(a);
	rr_segment_close(seg);
	clean();
	return 0;
}

/* A new apply seeded from the tables of an old one commits the same way (a restart). */
static int test_seed_tables(void)
{
	rr_apply_t *a = NULL;
	rr_apply_t *b = NULL;
	rr_prepared_info_t info;
	rr_prepared_row_t rows[2];
	rr_decided_row_t d;
	rr_txn_outcome_t outcome;
	uint8_t ids[8];
	uint64_t tss[8];
	uint64_t count;
	uint64_t index;

	CHECK(open_segment() == 0);
	CHECK(build_all() == 0);
	CHECK(apply_new(&a, 0) == RR_OK);
	CHECK(apply_to(a, 1, 3) == 0);

	for (size_t i = 0; i < 2; i++) {
		CHECK(rr_apply_prepared_at(a, i, &info) == RR_OK);
		rows[i] = (rr_prepared_row_t) {.index = info.index,
		                               .producer_id = info.producer_id,
		                               .txn_seq = info.txn_seq,
		                               .prepare_ts_us = info.prepare_ts_us,
		                               .payload_len = info.payload_len,
		                               .msg_count = info.msg_count};
		memcpy(rows[i].owner, info.owner, RR_PRINCIPAL_HASH_BYTES);
	}

	CHECK(rr_apply_prepared_at(a, 2, &info) == RR_ERR_NOT_FOUND);
	CHECK(rr_apply_sync(a, &index) == RR_OK && index == 3);

	CHECK(apply_new(&b, 3) == RR_OK);
	CHECK(rr_apply_prepared_load(b, rows, 2) == RR_OK);
	static const uint8_t no_owner[RR_PRINCIPAL_HASH_BYTES] = {0};

	CHECK(rr_apply_decided_add(b, 99, 1, RR_TXN_OUTCOME_ABORTED, no_owner) == RR_OK);
	CHECK(rr_apply_decided_count(b) == 1);
	CHECK(rr_apply_decided_at(b, 0, &d) == RR_OK && d.index == 99);
	CHECK(rr_apply_decided_find(b, 99, &outcome) == RR_OK && outcome == RR_TXN_OUTCOME_ABORTED);
	CHECK(rr_apply_topic_next_seq(b, TOPIC, &index) == RR_OK);

	/* The segment holds the direct commit, so the next sequence of the seeded apply is 1 less. */
	CHECK(rr_segment_next_offset(seg) == 1);

	/* Seed the topic position as the checkpoint would: one message written. The rows point into a.
	 */
	rr_apply_destroy(b);
	{
		rr_apply_topic_t t = {TOPIC, 1, &seg, 2, (const uint64_t[]) {1}, NULL, 0};
		rr_apply_log_ops_t ops = {read_prepare, NULL};

		CHECK(rr_apply_create(3, segment_buf, &b) == RR_OK);
		rr_apply_set_log_ops(b, &ops);
		CHECK(rr_apply_add_topic(b, &t) == RR_OK);
		CHECK(rr_apply_prepared_load(b, rows, 2) == RR_OK);
	}

	rr_apply_destroy(a);
	CHECK(apply_to(b, 4, 5) == 0);
	CHECK(rr_apply_prepared_count(b) == 0);
	CHECK(rr_apply_sync(b, &index) == RR_OK);
	CHECK(read_segment(ids, tss, &count) == 0);
	CHECK(count == 3 && ids[1] == 1 && ids[2] == 2);

	rr_apply_destroy(b);
	rr_segment_close(seg);
	clean();
	return 0;
}

static int test_bad_entries(void)
{
	rr_apply_t *a = NULL;
	rr_txlog_entry_t e;
	uint8_t bad[BUF_MAX];

	CHECK(open_segment() == 0);
	CHECK(build_all() == 0);

	/* A PREPARE with no owner is corrupt. */
	CHECK(apply_new(&a, 0) == RR_OK);
	memset(bad, 0, sizeof(bad));
	rr_txn_payload_head_encode(bad, 0, 1, 1, 1000);
	e = entry(1);
	e.payload = bad;
	e.payload_len = RR_TXN_PAYLOAD_FIXED_BYTES;
	CHECK(rr_apply_entry(a, &e) == RR_ERR_CORRUPT);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_IO);
	rr_apply_destroy(a);

	/* A PREPARE for an unknown topic is corrupt. */
	CHECK(build_prepare(1, 1, 2, 1000) == 0);
	CHECK(rr_apply_create(0, segment_buf, &a) == RR_OK);
	e = entry(1);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_CORRUPT);
	rr_apply_destroy(a);

	/* A failed read of the PREPARE entry stops the apply: the node cannot skip a decision. */
	CHECK(apply_new(&a, 0) == RR_OK);
	CHECK(apply_to(a, 1, 3) == 0);
	fail_reads = 1;
	e = entry(4);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_IO);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_IO);
	rr_apply_destroy(a);

	/* Without log ops a commit decision is unimplemented, an abort needs none. */
	CHECK(rr_apply_create(0, segment_buf, &a) == RR_OK);
	{
		rr_apply_topic_t t = {TOPIC, 1, &seg, 1, NULL, NULL, 0};

		CHECK(rr_apply_add_topic(a, &t) == RR_OK);
	}
	CHECK(apply_to(a, 1, 3) == 0);
	e = entry(4);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_UNIMPL);
	rr_apply_destroy(a);

	rr_segment_close(seg);
	clean();
	return 0;
}

/* Every PREPARE entry reads back as the same bytes: ctx is the payload. */
static rr_status_t read_same(void *ctx, uint64_t index, uint8_t *out, size_t len)
{
	(void) index;
	memcpy(out, ctx, len);
	return RR_OK;
}

static int test_retention(void)
{
	rr_apply_t *a = NULL;
	rr_txn_outcome_t outcome;
	uint8_t prep[64];
	uint8_t dec[RR_TXN_DECISION_BYTES];
	size_t head = rr_txn_prepare_head_encode(prep, 0, 1, 1, 1000, owner_hash());

	CHECK(open_segment() == 0);
	CHECK(apply_new(&a, 0) == RR_OK);

	rr_apply_log_ops_t same = {read_same, prep};

	rr_apply_set_log_ops(a, &same);
	rr_apply_set_decided_retention(a, 1000);

	/* 1,024 decisions at time 1,000, the last at time 1,000,000: the first 1,023 are dropped. */
	for (uint32_t i = 1; i <= 2048; i += 2) {
		rr_txlog_entry_t e = {0};

		e.index = i;
		e.kind = RR_TXLOG_PREPARE;
		e.payload = prep;
		e.payload_len = (uint32_t) head;
		CHECK(rr_apply_entry(a, &e) == RR_OK);

		rr_txn_decision_encode(dec, 1, i, i == 2047 ? 1000000 : 1000, i);
		e.index = i + 1;
		e.kind = RR_TXLOG_ABORT;
		e.payload = dec;
		e.payload_len = RR_TXN_DECISION_BYTES;
		CHECK(rr_apply_entry(a, &e) == RR_OK);
	}

	CHECK(rr_apply_decided_find(a, 1, &outcome) == RR_ERR_NOT_FOUND);
	CHECK(rr_apply_decided_find(a, 2047, &outcome) == RR_OK && outcome == RR_TXN_OUTCOME_ABORTED);
	CHECK(rr_apply_decided_find(a, 2049, &outcome) == RR_ERR_NOT_FOUND);
	CHECK(rr_apply_decided_count(a) == 1);

	rr_apply_destroy(a);
	rr_segment_close(seg);
	clean();
	return 0;
}

#define SEG2_PATH DIR_NAME "/seg2.prt"

static int build_drop(uint32_t index, uint32_t topic_id, const char *name)
{
	rr_drop_t d = {.topic_id = topic_id};
	size_t len = 0;

	snprintf(d.name, sizeof(d.name), "%s", name);
	CHECK(rr_drop_encode(&d, bufs[index], &len) == RR_OK);
	lens[index] = (uint32_t) len;
	kinds[index] = RR_TXLOG_TOPIC_DROP;
	return 0;
}

/* A drop aborts every prepared transaction with a message for the topic, whole, and no other. */
static int test_drop_aborts_prepared(void)
{
	rr_apply_t *a = NULL;
	rr_segment_t *seg2 = NULL;
	rr_segment_config_t cfg = {0};
	rr_topic_def_t def1 = {.topic_id = TOPIC, .partition_count = 1, .name = "orders"};
	rr_topic_def_t def2 = {.topic_id = TOPIC + 1, .partition_count = 1, .name = "payments"};
	rr_apply_topic_t t1 = {TOPIC, 1, &seg, 1, NULL, &def1, 0};
	rr_apply_topic_t t2 = {TOPIC + 1, 1, &seg2, 1, NULL, &def2, 0};
	rr_apply_log_ops_t ops = {read_prepare, NULL};
	rr_txn_outcome_t outcome;
	rr_prepared_info_t info;
	const uint32_t both[2] = {TOPIC, TOPIC + 1};
	const uint32_t second[1] = {TOPIC + 1};
	uint64_t seq = 0;

	CHECK(open_segment() == 0);
	cfg.path = SEG2_PATH;
	cfg.group_id = GROUP;
	cfg.segment_id = 1;
	cfg.partition_map_version = 1;
	CHECK(rr_segment_create(&cfg, &seg2) == RR_OK);
	memset(kinds, 0, sizeof(kinds));
	CHECK(build_prepare(1, 1, 2, 1000) == 0);
	CHECK(build_prepare_on(2, 5, 2, both, 2000) == 0);
	CHECK(build_prepare_on(3, 9, 1, second, 3000) == 0);
	CHECK(build_drop(4, TOPIC, "orders") == 0);
	CHECK(build_decision(5, RR_TXLOG_COMMIT, 3, 5000) == 0);
	CHECK(build_prepare(6, 20, 1, 6000) == 0);
	CHECK(build_decision(7, RR_TXLOG_COMMIT, 1, 7000) == 0);

	CHECK(rr_apply_create(0, segment_buf, &a) == RR_OK);
	rr_apply_set_log_ops(a, &ops);
	CHECK(rr_apply_add_topic(a, &t1) == RR_OK && rr_apply_add_topic(a, &t2) == RR_OK);
	CHECK(apply_to(a, 1, 3) == 0 && rr_apply_prepared_count(a) == 3);

	size_t named = 0;

	CHECK(rr_apply_prepared_topic_count(a, TOPIC, &named) == RR_OK && named == 2);
	CHECK(rr_apply_prepared_topic_count(a, TOPIC + 1, &named) == RR_OK && named == 2);
	CHECK(rr_apply_prepared_topic_count(a, 99, &named) == RR_OK && named == 0);
	fail_reads = 1;
	CHECK(rr_apply_prepared_topic_count(a, TOPIC, &named) == RR_ERR_IO);
	CHECK(apply_to(a, 4, 4) == 0);

	/* Prepared 1 and 2 name the dropped topic (2 also names the live one). Prepared 3 stays. */
	CHECK(rr_apply_prepared_count(a) == 1 && rr_apply_prepared_bytes(a) == lens[3]);
	CHECK(rr_apply_prepared_find(a, 3, &info) == RR_OK);
	CHECK(rr_apply_decided_find(a, 1, &outcome) == RR_OK && outcome == RR_TXN_OUTCOME_ABORTED);
	CHECK(rr_apply_decided_find(a, 2, &outcome) == RR_OK && outcome == RR_TXN_OUTCOME_ABORTED);
	CHECK(rr_apply_decided_find(a, 3, &outcome) == RR_ERR_NOT_FOUND);
	CHECK(rr_apply_decided_owned_by(a, 2, (const uint8_t *) principal, sizeof(principal) - 1));
	CHECK(rr_apply_topic_next_seq(a, TOPIC + 1, &seq) == RR_OK && seq == 1);

	/* The prepared transaction of the live topic still commits. */
	CHECK(apply_to(a, 5, 5) == 0);
	CHECK(rr_apply_prepared_count(a) == 0);
	CHECK(rr_apply_topic_next_seq(a, TOPIC + 1, &seq) == RR_OK && seq == 2);

	/* A prepare for the dropped topic that comes after the drop is ignored. A late commit of an
	 * aborted transaction is a no-op too. */
	CHECK(apply_to(a, 6, 7) == 0);
	CHECK(rr_apply_prepared_count(a) == 0 && rr_apply_applied_index(a) == 7);
	CHECK(rr_apply_decided_find(a, 1, &outcome) == RR_OK && outcome == RR_TXN_OUTCOME_ABORTED);

	rr_apply_destroy(a);
	rr_segment_close(seg2);
	rr_segment_close(seg);
	clean();
	return 0;
}

/* A PREPARE reserves the ids of its messages: the transaction promises a COMMIT that cannot clash.
 */
static int test_prepare_reserves_ids(void)
{
	rr_apply_t *a = NULL;
	uint32_t dropped = 0;
	bool rejected = false;
	uint64_t index;

	CHECK(open_segment() == 0);
	memset(kinds, 0, sizeof(kinds));
	CHECK(build_prepare(1, 1, 2, 1000) == 0); /* ids 1 and 2 */
	CHECK(build_prepare(2, 2, 2, 2000) == 0); /* ids 2 and 3: 2 is reserved */
	CHECK(build_direct(3, 1, 3000) == 0);     /* id 1 is reserved */
	CHECK(build_direct(4, 8, 4000) == 0);     /* id 8 is free */
	CHECK(build_decision(5, RR_TXLOG_ABORT, 1, 5000) == 0);
	CHECK(build_direct(6, 1, 6000) == 0);     /* id 1 is free again */
	CHECK(build_prepare(7, 3, 1, 7000) == 0); /* id 3: the rejected prepare left nothing */
	CHECK(build_decision(8, RR_TXLOG_COMMIT, 7, 8000) == 0);
	CHECK(build_prepare(9, 3, 1, 9000) == 0); /* id 3 is committed now */
	CHECK(apply_new(&a, 0) == RR_OK);

	CHECK(apply_to(a, 1, 1) == 0);
	CHECK(rr_apply_prepared_count(a) == 1);

	/* A second prepare with a taken id is rejected as a whole and leaves no row. */
	CHECK(apply_to(a, 2, 2) == 0);
	CHECK(rr_apply_prepared_count(a) == 1);
	CHECK(rr_apply_take_result(a, 2, &dropped, &rejected) && rejected && dropped == 0);

	/* A direct commit of a reserved id is dropped, one of a free id is written. */
	CHECK(apply_to(a, 3, 3) == 0);
	CHECK(rr_apply_take_result(a, 3, &dropped, &rejected) && dropped == 1 && !rejected);
	CHECK(rr_segment_next_offset(seg) == 0);
	CHECK(apply_to(a, 4, 4) == 0);
	CHECK(rr_segment_next_offset(seg) == 1);

	/* An abort gives the ids back. */
	CHECK(apply_to(a, 5, 6) == 0);
	CHECK(rr_apply_prepared_count(a) == 0);
	CHECK(!rr_apply_take_result(a, 6, &dropped, &rejected));
	CHECK(rr_segment_next_offset(seg) == 2);

	/* A commit decision turns the reservation into the message: nothing is dropped. */
	CHECK(apply_to(a, 7, 8) == 0);
	CHECK(rr_apply_prepared_count(a) == 0);
	CHECK(rr_segment_next_offset(seg) == 3);
	CHECK(rr_apply_topic_next_seq(a, TOPIC, &index) == RR_OK && index == 4);

	/* The id is committed, so a new prepare of it is rejected. */
	CHECK(apply_to(a, 9, 9) == 0);
	CHECK(rr_apply_prepared_count(a) == 0);
	CHECK(rr_apply_take_result(a, 9, &dropped, &rejected) && rejected);

	rr_apply_destroy(a);
	rr_segment_close(seg);
	clean();
	return 0;
}

/* A PREPARE with the messages of an open prepared transaction of the same owner gets its id. */
static int test_prepare_repeat(void)
{
	rr_apply_t *a = NULL;
	uint64_t txn = 0;

	CHECK(open_segment() == 0);
	memset(kinds, 0, sizeof(kinds));
	CHECK(build_prepare(1, 1, 2, 1000) == 0); /* ids 1 and 2 */
	CHECK(build_prepare(2, 1, 2, 2000) == 0); /* the same */
	CHECK(build_prepare(3, 1, 1, 3000) == 0); /* a part of it */
	CHECK(build_prepare(4, 1, 3, 4000) == 0); /* one more */
	CHECK(build_prepare(5, 1, 2, 5000) == 0); /* the same from another owner */
	bufs[5][RR_TXN_PAYLOAD_FIXED_BYTES] ^= 1u;
	CHECK(build_prepare(6, 3, 2, 6000) == 0); /* ids 3 and 4 */
	CHECK(build_prepare(7, 2, 2, 7000) == 0); /* ids 2 and 3: one of each transaction */
	CHECK(build_decision(8, RR_TXLOG_ABORT, 1, 8000) == 0);
	CHECK(build_prepare(9, 1, 2, 9000) == 0); /* the first is gone: a new transaction */
	CHECK(build_decision(10, RR_TXLOG_COMMIT, 9, 10000) == 0);
	CHECK(build_prepare(11, 1, 2, 11000) == 0); /* committed */
	CHECK(apply_new(&a, 0) == RR_OK);

	CHECK(apply_to(a, 1, 7) == 0);
	CHECK(rr_apply_prepared_count(a) == 2);
	CHECK(rr_apply_take_prepare(a, 1, &txn) == RR_OK && txn == 1);
	CHECK(rr_apply_take_prepare(a, 2, &txn) == RR_OK && txn == 1);
	CHECK(rr_apply_take_prepare(a, 3, &txn) == RR_ERR_CONFLICT);
	CHECK(rr_apply_take_prepare(a, 4, &txn) == RR_ERR_CONFLICT);
	CHECK(rr_apply_take_prepare(a, 5, &txn) == RR_ERR_CONFLICT);
	CHECK(rr_apply_take_prepare(a, 6, &txn) == RR_OK && txn == 6);
	CHECK(rr_apply_take_prepare(a, 7, &txn) == RR_ERR_CONFLICT);

	CHECK(apply_to(a, 8, 9) == 0);
	CHECK(rr_apply_take_prepare(a, 9, &txn) == RR_OK && txn == 9);
	CHECK(apply_to(a, 10, 11) == 0);
	CHECK(rr_apply_take_prepare(a, 11, &txn) == RR_ERR_CONFLICT);

	rr_apply_destroy(a);
	rr_segment_close(seg);
	clean();
	return 0;
}

/* A restart rebuilds the reservations from the prepared table: a taken id stays taken. */
static int test_reservations_survive_restore(void)
{
	rr_apply_t *a = NULL;
	rr_prepared_row_t rows[1];
	rr_prepared_info_t info;
	uint32_t dropped = 0;
	bool rejected = false;

	CHECK(open_segment() == 0);
	memset(kinds, 0, sizeof(kinds));
	CHECK(build_prepare(1, 1, 2, 1000) == 0);
	CHECK(build_direct(2, 2, 2000) == 0);
	CHECK(build_decision(3, RR_TXLOG_COMMIT, 1, 3000) == 0);
	CHECK(apply_new(&a, 0) == RR_OK);
	CHECK(apply_to(a, 1, 1) == 0);
	CHECK(rr_apply_prepared_find(a, 1, &info) == RR_OK);
	rr_apply_destroy(a);

	/* A new apply with the row from the checkpoint and no reservation yet. */
	rows[0] = (rr_prepared_row_t) {.index = 1,
	                               .producer_id = 1,
	                               .txn_seq = 1,
	                               .prepare_ts_us = 1000,
	                               .payload_len = lens[1],
	                               .msg_count = 2};
	memcpy(rows[0].owner, owner_hash(), RR_PRINCIPAL_HASH_BYTES);
	CHECK(apply_new(&a, 1) == RR_OK);
	CHECK(rr_apply_prepared_load(a, rows, 1) == RR_OK);
	CHECK(rr_apply_ids_restore(a) == RR_OK);

	/* Id 2 is reserved by the prepared transaction again. */
	CHECK(apply_to(a, 2, 2) == 0);
	CHECK(rr_apply_take_result(a, 2, &dropped, &rejected) && dropped == 1);
	CHECK(rr_segment_next_offset(seg) == 0);

	/* And its commit writes both messages. */
	CHECK(apply_to(a, 3, 3) == 0);
	CHECK(rr_segment_next_offset(seg) == 2);

	rr_apply_destroy(a);
	rr_segment_close(seg);
	clean();
	return 0;
}

/* A committed reservation becomes a message of its own partition: a repeat of it is dropped. */
static int test_settle_in_partition(void)
{
	rr_apply_t *a = NULL;
	rr_segment_t *segs[2] = {NULL, NULL};
	rr_segment_config_t cfg = {0};
	rr_apply_log_ops_t ops = {read_prepare, NULL};
	uint8_t id[RR_IDEM_KEY_BYTES];
	uint32_t dropped = 0;
	bool rejected = false;
	uint8_t v = 1;

	memset(id, v, sizeof(id));

	while (rr_partition_for(id, 2) != 1) {
		memset(id, ++v, sizeof(id));
	}

	CHECK(open_segment() == 0);
	segs[0] = seg;
	cfg.path = DIR_NAME "/seg1.prt";
	cfg.group_id = GROUP;
	cfg.segment_id = 1;
	cfg.partition_map_version = 1;
	CHECK(rr_segment_create(&cfg, &segs[1]) == RR_OK);

	rr_apply_topic_t t = {TOPIC, 2, segs, 1, NULL, NULL, 0};

	memset(kinds, 0, sizeof(kinds));
	CHECK(build_prepare(1, v, 1, 1000) == 0);
	CHECK(build_decision(2, RR_TXLOG_COMMIT, 1, 2000) == 0);
	CHECK(build_direct(3, v, 3000) == 0);
	CHECK(build_prepare(4, v, 1, 4000) == 0);
	CHECK(rr_apply_create(0, segment_buf, &a) == RR_OK);
	rr_apply_set_log_ops(a, &ops);
	CHECK(rr_apply_add_topic(a, &t) == RR_OK);

	CHECK(apply_to(a, 1, 2) == 0);
	CHECK(rr_apply_prepared_count(a) == 0 && rr_segment_next_offset(segs[1]) == 1);
	CHECK(apply_to(a, 3, 3) == 0);
	CHECK(rr_apply_take_result(a, 3, &dropped, &rejected) && dropped == 1 && !rejected);
	CHECK(apply_to(a, 4, 4) == 0);
	CHECK(rr_apply_take_result(a, 4, &dropped, &rejected) && rejected);
	CHECK(rr_segment_next_offset(segs[0]) == 0 && rr_segment_next_offset(segs[1]) == 1);

	rr_apply_destroy(a);
	rr_segment_close(segs[1]);
	rr_segment_close(seg);
	clean();
	return 0;
}

int main(void)
{
	CHECK(test_drop_aborts_prepared() == 0);
	CHECK(test_prepare_commit_abort() == 0);
	CHECK(test_seed_tables() == 0);
	CHECK(test_bad_entries() == 0);
	CHECK(test_retention() == 0);
	CHECK(test_prepare_reserves_ids() == 0);
	CHECK(test_prepare_repeat() == 0);
	CHECK(test_reservations_survive_restore() == 0);
	CHECK(test_settle_in_partition() == 0);
	printf("apply_prepare ok\n");
	return 0;
}
