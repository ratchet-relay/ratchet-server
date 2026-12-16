/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/format/config_payload.h"
#include "ratchet/format/partition.h"
#include "ratchet/format/setting_payload.h"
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

#define DIR_NAME "test_apply.d"
#define GROUP 3u
#define TOPIC_A 10u
#define TOPIC_B 20u
#define PARTS_A 3u
#define PARTS_B 1u
#define MSG_COUNT 12u
#define ENTRY_COUNT 3u

typedef struct msg_def {
	uint32_t entry; /* 1-based log index */
	uint32_t topic;
	uint8_t id; /* nonzero, also the first byte of the value */
} msg_def_t;

static const msg_def_t defs[MSG_COUNT] = {{1, TOPIC_A, 1},  {1, TOPIC_A, 2},  {1, TOPIC_A, 3},
                                          {1, TOPIC_A, 4},  {1, TOPIC_B, 5},  {2, TOPIC_A, 6},
                                          {2, TOPIC_A, 7},  {2, TOPIC_A, 8},  {3, TOPIC_B, 9},
                                          {3, TOPIC_B, 10}, {3, TOPIC_A, 11}, {3, TOPIC_A, 12}};

static uint64_t entry_ts(uint32_t entry)
{
	return 1000u * entry;
}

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

static rr_segment_t *segs_a[PARTS_A];
static rr_segment_t *segs_b[PARTS_B];

static int open_segments(void)
{
	clean();
	CHECK(rr_dir_create(DIR_NAME) == RR_OK);

	for (uint32_t p = 0; p < PARTS_A + PARTS_B; p++) {
		char path[128];
		rr_segment_config_t cfg = {0};
		rr_segment_t **dst = p < PARTS_A ? &segs_a[p] : &segs_b[p - PARTS_A];

		snprintf(path, sizeof(path), "%s/seg-%u.prt", DIR_NAME, p);
		cfg.path = path;
		cfg.group_id = GROUP;
		cfg.segment_id = p;
		cfg.partition_map_version = 1;
		CHECK(rr_segment_create(&cfg, dst) == RR_OK);
	}

	return 0;
}

static void close_segments(void)
{
	for (uint32_t p = 0; p < PARTS_A; p++) {
		rr_segment_close(segs_a[p]);
	}

	for (uint32_t p = 0; p < PARTS_B; p++) {
		rr_segment_close(segs_b[p]);
	}
}

static uint8_t payloads[ENTRY_COUNT + 1][1024];
static size_t payload_lens[ENTRY_COUNT + 1];
static rr_txn_msg_t msgs[ENTRY_COUNT + 1][MSG_COUNT];
static uint8_t values[MSG_COUNT][1];

static int build_entries(void)
{
	for (uint32_t e = 1; e <= ENTRY_COUNT; e++) {
		uint32_t n = 0;

		for (uint32_t i = 0; i < MSG_COUNT; i++) {
			if (defs[i].entry != e) {
				continue;
			}

			rr_txn_msg_t *m = &msgs[e][n++];

			values[i][0] = defs[i].id;
			memset(m, 0, sizeof(*m));
			m->topic_id = defs[i].topic;
			m->rec.payload_tag = 7;
			memset(m->rec.idem_key, defs[i].id, RR_IDEM_KEY_BYTES);
			m->rec.value = values[i];
			m->rec.value_len = 1;
		}

		rr_txn_payload_t p = {1, e, entry_ts(e), msgs[e], n};

		CHECK(rr_txn_payload_encode(&p, payloads[e], sizeof(payloads[e]), &payload_lens[e]) ==
		      RR_OK);
	}

	return 0;
}

static rr_txlog_entry_t entry(uint32_t index, uint8_t kind)
{
	rr_txlog_entry_t e = {0};

	e.index = index;
	e.term = 1;
	e.kind = kind;
	e.group_id = GROUP;

	if (kind == RR_TXLOG_COMMIT && index >= 1 && index <= ENTRY_COUNT) {
		e.payload = payloads[index];
		e.payload_len = (uint32_t) payload_lens[index];
	}

	return e;
}

static rr_status_t apply_new(rr_apply_t **a, uint64_t applied)
{
	rr_status_t st = rr_apply_create(applied, segment_buf, a);

	if (st != RR_OK) {
		return st;
	}

	rr_apply_topic_t ta = {TOPIC_A, PARTS_A, segs_a, 1, NULL, NULL, 0};
	rr_apply_topic_t tb = {TOPIC_B, PARTS_B, segs_b, 1, NULL, NULL, 0};

	st = rr_apply_add_topic(*a, &tb);

	if (st == RR_OK) {
		st = rr_apply_add_topic(*a, &ta);
	}

	return st;
}

static uint32_t expected_seq(const msg_def_t *d)
{
	uint32_t seq = 0;

	for (uint32_t i = 0; i < MSG_COUNT; i++) {
		if (defs[i].topic == d->topic) {
			seq++;
		}

		if (&defs[i] == d) {
			break;
		}
	}

	return seq;
}

static const msg_def_t *def_for_id(uint8_t id)
{
	for (uint32_t i = 0; i < MSG_COUNT; i++) {
		if (defs[i].id == id) {
			return &defs[i];
		}
	}

	return NULL;
}

/* Read a segment from disk and check every record against the expected model. */
static int verify_segment(uint32_t seg_no, uint32_t topic, uint32_t part, uint32_t part_count,
                          uint64_t *found)
{
	char path[128];
	rr_segment_reader_t *r = NULL;
	rr_block_view_t bv;
	bool got = true;
	uint64_t count = 0;
	uint64_t prev_seq = 0;

	snprintf(path, sizeof(path), "%s/seg-%u.prt", DIR_NAME, seg_no);
	CHECK(rr_segment_reader_open(path, NULL, &r) == RR_OK);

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

			const msg_def_t *d = def_for_id(rec.value[0]);
			uint64_t seq = bv.hdr.base_seq + rec.seq_delta;

			CHECK(d != NULL && d->topic == topic);
			CHECK(rec.idem_key[0] == d->id && rec.payload_tag == 7);
			CHECK(rr_partition_for(rec.idem_key, part_count) == part);
			CHECK(bv.hdr.base_offset + rec.offset_delta == count);
			CHECK(seq == expected_seq(d) && seq > prev_seq);
			CHECK(bv.hdr.base_ts_us + rec.ts_delta_us == entry_ts(d->entry));
			prev_seq = seq;
			count++;
		}
	}

	rr_segment_reader_close(r);
	*found = count;
	return 0;
}

static int verify_all(void)
{
	uint64_t total_a = 0;
	uint64_t total_b = 0;

	for (uint32_t p = 0; p < PARTS_A; p++) {
		uint64_t n;

		CHECK(verify_segment(p, TOPIC_A, p, PARTS_A, &n) == 0);
		CHECK(n == rr_segment_next_offset(segs_a[p]));
		total_a += n;
	}

	for (uint32_t p = 0; p < PARTS_B; p++) {
		uint64_t n;

		CHECK(verify_segment(PARTS_A + p, TOPIC_B, p, PARTS_B, &n) == 0);
		CHECK(n == rr_segment_next_offset(segs_b[p]));
		total_b += n;
	}

	CHECK(total_a == 9 && total_b == 3);
	return 0;
}

static uint64_t pending_all(void)
{
	uint64_t sum = 0;

	for (uint32_t p = 0; p < PARTS_A; p++) {
		sum += rr_segment_writeback_pending(segs_a[p]);
	}

	for (uint32_t p = 0; p < PARTS_B; p++) {
		sum += rr_segment_writeback_pending(segs_b[p]);
	}

	return sum;
}

/* The size trigger writes back a segment at the limit; the pass writes back every segment. */
static int test_writeback(void)
{
	rr_apply_t *a = NULL;
	rr_txlog_entry_t e1 = entry(1, RR_TXLOG_COMMIT);
	rr_txlog_entry_t e2 = entry(2, RR_TXLOG_COMMIT);
	rr_txlog_entry_t e3 = entry(3, RR_TXLOG_COMMIT);

	CHECK(open_segments() == 0 && build_entries() == 0);

	for (uint32_t p = 0; p < PARTS_A + PARTS_B; p++) {
		CHECK(rr_segment_writeback(p < PARTS_A ? segs_a[p] : segs_b[p - PARTS_A]) == RR_OK);
	}

	CHECK(apply_new(&a, 0) == RR_OK && pending_all() == 0);
	rr_apply_writeback_set_bytes(a, 1);
	CHECK(rr_apply_entry(a, &e1) == RR_OK && pending_all() == 0);
	rr_apply_writeback_set_bytes(a, 0);
	CHECK(rr_apply_entry(a, &e2) == RR_OK && pending_all() > 0);
	CHECK(rr_apply_writeback_all(a) == RR_OK && pending_all() == 0);
	rr_apply_writeback_set_bytes(a, 1u << 20);
	CHECK(rr_apply_entry(a, &e3) == RR_OK && pending_all() > 0);
	CHECK(verify_all() == 0);
	rr_apply_destroy(a);
	close_segments();
	return 0;
}

static int test_apply_and_replay(void)
{
	rr_apply_t *a = NULL;
	rr_apply_t *b = NULL;
	rr_apply_t *c = NULL;
	uint64_t seq;
	uint64_t synced;

	CHECK(open_segments() == 0 && build_entries() == 0);

	CHECK(apply_new(&a, 0) == RR_OK);

	rr_txlog_entry_t e1 = entry(1, RR_TXLOG_COMMIT);

	CHECK(rr_apply_entry(a, &e1) == RR_OK && rr_apply_applied_index(a) == 1);
	CHECK(rr_apply_entry(a, &e1) == RR_OK && rr_apply_applied_index(a) == 1);
	rr_apply_destroy(a);

	CHECK(apply_new(&b, 0) == RR_OK);

	rr_txlog_entry_t e2 = entry(2, RR_TXLOG_COMMIT);
	rr_txlog_entry_t e3 = entry(3, RR_TXLOG_COMMIT);

	CHECK(rr_apply_entry(b, &e1) == RR_OK);
	CHECK(rr_apply_entry(b, &e2) == RR_OK);
	CHECK(rr_apply_entry(b, &e3) == RR_OK);
	CHECK(rr_apply_applied_index(b) == 3);
	CHECK(rr_apply_topic_next_seq(b, TOPIC_A, &seq) == RR_OK && seq == 10);
	CHECK(rr_apply_topic_next_seq(b, TOPIC_B, &seq) == RR_OK && seq == 4);
	CHECK(rr_apply_topic_next_seq(b, 99, &seq) == RR_ERR_NOT_FOUND);
	CHECK(rr_apply_sync(b, &synced) == RR_OK && synced == 3);
	CHECK(verify_all() == 0);
	rr_apply_destroy(b);

	CHECK(apply_new(&c, 0) == RR_OK);
	CHECK(rr_apply_entry(c, &e1) == RR_OK && rr_apply_entry(c, &e2) == RR_OK);
	CHECK(rr_apply_entry(c, &e3) == RR_OK);
	CHECK(rr_apply_topic_next_seq(c, TOPIC_A, &seq) == RR_OK && seq == 10);
	CHECK(verify_all() == 0);
	rr_apply_destroy(c);
	close_segments();
	return 0;
}

static int test_entry_rules(void)
{
	rr_apply_t *a = NULL;

	CHECK(open_segments() == 0 && build_entries() == 0);
	CHECK(apply_new(&a, 0) == RR_OK);

	rr_txlog_entry_t noop = entry(1, RR_TXLOG_NOOP);
	rr_txlog_entry_t gap = entry(3, RR_TXLOG_COMMIT);
	rr_txlog_entry_t prep = entry(2, 99);
	rr_txlog_entry_t cfg = entry(2, RR_TXLOG_CONFIG);
	rr_config_change_t change = {.op = RR_CONFIG_PROMOTE, .node_id = 2};
	uint8_t change_buf[RR_CONFIG_PAYLOAD_MAX_BYTES];
	size_t change_len = 0;

	CHECK(rr_config_payload_encode(&change, change_buf, &change_len) == RR_OK);
	cfg.payload = change_buf;
	cfg.payload_len = (uint32_t) change_len;

	CHECK(rr_apply_entry(a, &noop) == RR_OK && rr_apply_applied_index(a) == 1);
	CHECK(rr_apply_entry(a, &gap) == RR_ERR_INVALID);
	CHECK(rr_apply_entry(a, &prep) == RR_ERR_UNIMPL && rr_apply_applied_index(a) == 1);
	CHECK(rr_apply_entry(a, &cfg) == RR_OK && rr_apply_applied_index(a) == 2);
	rr_apply_destroy(a);
	close_segments();
	return 0;
}

/* A SETTING entry only has to decode here: the server applies the value. */
static int test_setting_entry(void)
{
	rr_apply_t *a = NULL;
	uint8_t good[RR_SETTING_PAYLOAD_BYTES];
	rr_setting_change_t c = {.key = 2, .value = 16};

	CHECK(apply_new(&a, 0) == RR_OK);
	CHECK(rr_setting_encode(&c, good) == RR_OK);

	rr_txlog_entry_t e = entry(1, RR_TXLOG_SETTING);

	e.payload = good;
	e.payload_len = sizeof(good);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_applied_index(a) == 1);

	/* A payload that does not decode stops apply. */
	uint8_t bad[RR_SETTING_PAYLOAD_BYTES];

	memcpy(bad, good, sizeof(bad));
	bad[0] = 9;

	rr_txlog_entry_t f = entry(2, RR_TXLOG_SETTING);

	f.payload = bad;
	f.payload_len = sizeof(bad);
	CHECK(rr_apply_entry(a, &f) == RR_ERR_CORRUPT && rr_apply_applied_index(a) == 1);
	CHECK(rr_apply_entry(a, &f) == RR_ERR_IO);
	rr_apply_destroy(a);
	return 0;
}

static int test_unknown_topic_breaks(void)
{
	rr_apply_t *a = NULL;
	rr_apply_t *only_a = NULL;
	rr_apply_topic_t ta = {TOPIC_A, PARTS_A, segs_a, 1, NULL, NULL, 0};
	uint64_t synced;

	CHECK(open_segments() == 0 && build_entries() == 0);
	CHECK(rr_apply_create(0, segment_buf, &only_a) == RR_OK &&
	      rr_apply_add_topic(only_a, &ta) == RR_OK);

	rr_txlog_entry_t e1 = entry(1, RR_TXLOG_COMMIT);

	CHECK(rr_apply_entry(only_a, &e1) == RR_ERR_CORRUPT);
	CHECK(rr_apply_entry(only_a, &e1) == RR_ERR_IO);
	CHECK(rr_apply_sync(only_a, &synced) == RR_ERR_IO);
	rr_apply_destroy(only_a);

	rr_txlog_entry_t bad = entry(1, RR_TXLOG_COMMIT);
	uint8_t junk[8] = {1};

	bad.payload = junk;
	bad.payload_len = sizeof(junk);
	CHECK(apply_new(&a, 0) == RR_OK);
	CHECK(rr_apply_entry(a, &bad) == RR_ERR_CORRUPT);
	rr_apply_destroy(a);
	close_segments();
	return 0;
}

static int test_add_topic_rules(void)
{
	rr_apply_t *a = NULL;
	rr_apply_topic_t t = {TOPIC_A, PARTS_A, segs_a, 1, NULL, NULL, 0};
	rr_apply_topic_t zero_parts = {5, 0, segs_a, 1, NULL, NULL, 0};
	rr_apply_topic_t zero_seq = {6, PARTS_A, segs_a, 0, NULL, NULL, 0};

	CHECK(open_segments() == 0);
	CHECK(rr_apply_create(0, segment_buf, &a) == RR_OK);
	CHECK(rr_apply_add_topic(a, &t) == RR_OK);
	CHECK(rr_apply_add_topic(a, &t) == RR_ERR_INVALID);
	CHECK(rr_apply_add_topic(a, &zero_parts) == RR_ERR_INVALID);
	CHECK(rr_apply_add_topic(a, &zero_seq) == RR_ERR_INVALID);
	rr_apply_destroy(a);
	close_segments();
	return 0;
}

int main(void)
{
	int rc = test_apply_and_replay() | test_entry_rules() | test_setting_entry() |
	         test_unknown_topic_breaks() | test_add_topic_rules() | test_writeback();

	clean();

	if (rc == 0) {
		puts("apply ok");
	}

	return rc;
}
