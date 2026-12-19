/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/format/partition.h"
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

#define DIR_NAME "test_apply_verdict.d"
#define GROUP 3u
#define TOPIC_COUNT 3u
#define PARTS_MAX 3u
#define MSGS_MAX 80u
#define KEPT_MAX 256u

typedef struct topic {
	uint32_t id;
	uint32_t parts;
	rr_segment_t *segs[PARTS_MAX];
} topic_t;

/* One message of an entry: the key is its id and its value. */
typedef struct item {
	uint32_t topic;
	uint32_t key;
} item_t;

static topic_t topics[TOPIC_COUNT] = {{10, 1, {NULL}}, {20, 3, {NULL}}, {30, 1, {NULL}}};
static uint8_t payload[64 * 1024];
static rr_txn_msg_t msgs[MSGS_MAX];
static uint8_t values[MSGS_MAX][4];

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

static void close_segments(void)
{
	for (uint32_t t = 0; t < TOPIC_COUNT; t++) {
		for (uint32_t p = 0; p < topics[t].parts; p++) {
			rr_segment_close(topics[t].segs[p]);
			topics[t].segs[p] = NULL;
		}
	}
}

static int new_apply(rr_apply_t **a)
{
	clean();
	CHECK(rr_dir_create(DIR_NAME) == RR_OK);
	CHECK(rr_apply_create(0, segment_buf, a) == RR_OK);

	for (uint32_t t = 0; t < TOPIC_COUNT; t++) {
		for (uint32_t p = 0; p < topics[t].parts; p++) {
			char path[128];
			rr_segment_config_t cfg = {0};

			snprintf(path, sizeof(path), "%s/seg-%u-%u.prt", DIR_NAME, (unsigned) topics[t].id,
			         (unsigned) p);
			cfg.path = path;
			cfg.group_id = GROUP;
			cfg.segment_id = topics[t].id * 10u + p;
			cfg.partition_map_version = 1;
			CHECK(rr_segment_create(&cfg, &topics[t].segs[p]) == RR_OK);
		}

		rr_apply_topic_t at = {topics[t].id, topics[t].parts, topics[t].segs, 1, NULL, NULL, 0};

		CHECK(rr_apply_add_topic(*a, &at) == RR_OK);
	}

	return 0;
}

static void end_apply(rr_apply_t *a)
{
	rr_apply_destroy(a);
	close_segments();
}

static void key_id(uint32_t key, uint8_t id[RR_IDEM_KEY_BYTES])
{
	memset(id, 0x5a, RR_IDEM_KEY_BYTES);
	id[0] = (uint8_t) key;
	id[1] = (uint8_t) (key >> 8);
	id[2] = (uint8_t) (key >> 16);
	id[3] = (uint8_t) (key >> 24);
}

/* Apply a COMMIT of these messages at the next index. *dropped gets the duplicates it reports. */
static int commit(rr_apply_t *a, const item_t *items, uint32_t count, uint32_t *dropped)
{
	rr_txlog_entry_t e = {0};
	size_t len = 0;
	bool rejected = false;

	CHECK(count <= MSGS_MAX);

	for (uint32_t i = 0; i < count; i++) {
		memset(&msgs[i], 0, sizeof(msgs[i]));
		memcpy(values[i], &items[i].key, sizeof(values[i]));
		msgs[i].topic_id = items[i].topic;
		msgs[i].rec.payload_tag = 7;
		key_id(items[i].key, msgs[i].rec.idem_key);
		msgs[i].rec.value = values[i];
		msgs[i].rec.value_len = sizeof(values[i]);
	}

	e.index = rr_apply_applied_index(a) + 1u;
	e.term = 1;
	e.kind = RR_TXLOG_COMMIT;
	e.group_id = GROUP;

	rr_txn_payload_t p = {1, e.index, 1000u * e.index, msgs, count};

	CHECK(rr_txn_payload_encode(&p, payload, sizeof(payload), &len) == RR_OK);
	e.payload = payload;
	e.payload_len = (uint32_t) len;
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_applied_index(a) == e.index);
	*dropped = 0;

	if (!rr_apply_take_result(a, e.index, dropped, &rejected)) {
		*dropped = 0;
	}

	CHECK(!rejected);
	return 0;
}

/* The files of the topic hold exactly these keys, at the sequences 1 to count in this order. */
static int holds(const rr_apply_t *a, const topic_t *t, const uint32_t *keys, uint32_t count)
{
	static uint32_t found[KEPT_MAX];
	uint32_t total = 0;
	uint64_t next = 0;

	CHECK(count < KEPT_MAX);
	memset(found, 0, sizeof(found));

	for (uint32_t p = 0; p < t->parts; p++) {
		char path[128];
		rr_segment_reader_t *r = NULL;
		rr_block_view_t bv;
		bool got = true;
		uint64_t offset = 0;
		uint64_t prev_seq = 0;

		snprintf(path, sizeof(path), "%s/seg-%u-%u.prt", DIR_NAME, (unsigned) t->id, (unsigned) p);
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
				uint32_t key;
				uint8_t id[RR_IDEM_KEY_BYTES];

				CHECK(rr_record_decode(bv.records + pos, bv.records_len - pos, &rec, &used) ==
				      RR_OK);
				pos += used;

				uint64_t seq = bv.hdr.base_seq + rec.seq_delta;

				CHECK(rec.value_len == sizeof(key));
				memcpy(&key, rec.value, sizeof(key));
				key_id(key, id);
				CHECK(memcmp(rec.idem_key, id, sizeof(id)) == 0);
				CHECK(rr_partition_for(rec.idem_key, t->parts) == p);
				CHECK(bv.hdr.base_offset + rec.offset_delta == offset);
				CHECK(seq > prev_seq && seq >= 1 && seq <= count && found[seq] == 0);
				CHECK(keys[seq - 1] == key);
				found[seq] = 1;
				prev_seq = seq;
				offset++;
				total++;
			}
		}

		rr_segment_reader_close(r);
		CHECK(offset == rr_segment_next_offset(t->segs[p]));
	}

	CHECK(total == count);
	CHECK(rr_apply_topic_next_seq(a, t->id, &next) == RR_OK && next == count + 1u);
	CHECK(atomic_load(rr_apply_topic_visible(a, t->id)) == count + 1u);
	return 0;
}

/* A duplicate at the first, a middle and the last place of an entry of three topics. */
static int test_duplicate_places(void)
{
	rr_apply_t *a = NULL;
	uint32_t dropped = 0;
	const item_t first[] = {{10, 1}, {20, 2}, {30, 3}, {20, 4}, {10, 5}};
	const item_t at_first[] = {{10, 1}, {20, 6}, {30, 7}};
	const item_t at_middle[] = {{10, 8}, {20, 2}, {30, 9}};
	const item_t at_last[] = {{10, 10}, {20, 11}, {30, 3}};
	const item_t two[] = {{20, 4}, {10, 12}, {20, 13}, {30, 9}};
	const uint32_t keys_10[] = {1, 5, 8, 10, 12};
	const uint32_t keys_20[] = {2, 4, 6, 11, 13};
	const uint32_t keys_30[] = {3, 7, 9};

	CHECK(new_apply(&a) == 0);
	CHECK(commit(a, first, 5, &dropped) == 0 && dropped == 0);
	CHECK(commit(a, at_first, 3, &dropped) == 0 && dropped == 1);
	CHECK(commit(a, at_middle, 3, &dropped) == 0 && dropped == 1);
	CHECK(commit(a, at_last, 3, &dropped) == 0 && dropped == 1);
	CHECK(commit(a, two, 4, &dropped) == 0 && dropped == 2);
	CHECK(rr_apply_sync(a, &(uint64_t) {0}) == RR_OK);
	CHECK(holds(a, &topics[0], keys_10, 5) == 0);
	CHECK(holds(a, &topics[1], keys_20, 5) == 0);
	CHECK(holds(a, &topics[2], keys_30, 3) == 0);
	end_apply(a);
	return 0;
}

/* An entry of duplicates alone writes nothing and moves no sequence. */
static int test_all_duplicates(void)
{
	rr_apply_t *a = NULL;
	uint32_t dropped = 0;
	const item_t first[] = {{10, 1}, {20, 2}, {30, 3}};
	const item_t again[] = {{30, 3}, {10, 1}, {20, 2}};
	const item_t after[] = {{20, 4}};
	const uint32_t keys_10[] = {1};
	const uint32_t keys_20[] = {2, 4};
	const uint32_t keys_30[] = {3};

	CHECK(new_apply(&a) == 0);
	CHECK(commit(a, first, 3, &dropped) == 0 && dropped == 0);

	uint64_t epoch = rr_apply_visible_epoch(a);

	CHECK(commit(a, again, 3, &dropped) == 0 && dropped == 3);
	CHECK(rr_apply_visible_epoch(a) == epoch);
	CHECK(holds(a, &topics[0], keys_10, 1) == 0);
	CHECK(holds(a, &topics[2], keys_30, 1) == 0);
	CHECK(commit(a, after, 1, &dropped) == 0 && dropped == 0);
	CHECK(rr_apply_sync(a, &(uint64_t) {0}) == RR_OK);
	CHECK(holds(a, &topics[1], keys_20, 2) == 0);
	end_apply(a);
	return 0;
}

/* Duplicates on both sides of the 64 messages whose marks need no allocation. */
static int test_many_messages(void)
{
	rr_apply_t *a = NULL;
	uint32_t dropped = 0;
	item_t items[MSGS_MAX];
	uint32_t keys_10[KEPT_MAX];
	uint32_t keys_20[KEPT_MAX];
	uint32_t n10 = 0;
	uint32_t n20 = 0;
	const item_t seed[] = {{10, 1000}, {10, 1001}, {10, 1002}, {10, 1003}};

	CHECK(new_apply(&a) == 0);
	CHECK(commit(a, seed, 4, &dropped) == 0 && dropped == 0);

	for (uint32_t i = 0; i < 4; i++) {
		keys_10[n10++] = seed[i].key;
	}

	/* 64 messages, the last one a duplicate. */
	for (uint32_t i = 0; i < 63; i++) {
		items[i] = (item_t) {20, 100u + i};
		keys_20[n20++] = items[i].key;
	}

	items[63] = (item_t) {10, 1000};
	CHECK(commit(a, items, 64, &dropped) == 0 && dropped == 1);

	/* 65 messages, the 65th a duplicate. */
	for (uint32_t i = 0; i < 64; i++) {
		items[i] = (item_t) {20, 200u + i};
		keys_20[n20++] = items[i].key;
	}

	items[64] = (item_t) {10, 1001};
	CHECK(commit(a, items, 65, &dropped) == 0 && dropped == 1);

	/* 66 messages: the first, the 64th and the 65th are duplicates, the 66th is new. */
	for (uint32_t i = 0; i < 66; i++) {
		items[i] = (item_t) {20, 300u + i};
	}

	items[0] = (item_t) {10, 1002};
	items[63] = (item_t) {20, 100};
	items[64] = (item_t) {10, 1003};
	items[65] = (item_t) {10, 1004};

	for (uint32_t i = 1; i < 63; i++) {
		keys_20[n20++] = items[i].key;
	}

	keys_10[n10++] = 1004;
	CHECK(commit(a, items, 66, &dropped) == 0 && dropped == 3);
	CHECK(rr_apply_sync(a, &(uint64_t) {0}) == RR_OK);
	CHECK(holds(a, &topics[0], keys_10, n10) == 0);
	CHECK(holds(a, &topics[1], keys_20, n20) == 0);
	end_apply(a);
	return 0;
}

int main(void)
{
	int rc = test_duplicate_places() | test_all_duplicates() | test_many_messages();

	clean();

	if (rc == 0) {
		puts("apply verdict ok");
	}

	return rc;
}
