/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/format/cursor.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/metafile.h"
#include "ratchet/storage/segment.h"
#include "ratchet/txn/apply.h"
#include "ratchet/txn/cursor.h"

static uint8_t segment_buf[RR_SEGMENT_BUF_BYTES];

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR_NAME "test_cursor.d"
#define GROUP 3u
#define TOPIC 5u

static int test_table_merge(void)
{
	rr_cursor_table_t *t = NULL;

	CHECK(rr_cursor_table_create(&t) == RR_OK);
	CHECK(rr_cursor_table_find(t, TOPIC, "a") == NULL);

	/* A new row, then the same generation keeps the larger value. */
	CHECK(rr_cursor_table_update(t, TOPIC, "a", 0, 10) == RR_OK);
	CHECK(rr_cursor_table_update(t, TOPIC, "a", 0, 7) == RR_OK);
	CHECK(rr_cursor_table_find(t, TOPIC, "a")->value == 10);
	CHECK(rr_cursor_table_update(t, TOPIC, "a", 0, 12) == RR_OK);
	CHECK(rr_cursor_table_find(t, TOPIC, "a")->value == 12);

	/* A higher generation replaces the row, even with a lower value. */
	CHECK(rr_cursor_table_update(t, TOPIC, "a", 2, 3) == RR_OK);
	CHECK(rr_cursor_table_find(t, TOPIC, "a")->generation == 2);
	CHECK(rr_cursor_table_find(t, TOPIC, "a")->value == 3);

	/* A lower generation is stale and changes nothing. */
	CHECK(rr_cursor_table_update(t, TOPIC, "a", 1, 99) == RR_ERR_CONFLICT);
	CHECK(rr_cursor_table_find(t, TOPIC, "a")->value == 3);

	/* A SET needs the expected generation and may move the value back. */
	CHECK(rr_cursor_table_update(t, TOPIC, "a", 2, 50) == RR_OK);
	CHECK(rr_cursor_table_set(t, TOPIC, "a", 1, 5) == RR_ERR_CONFLICT);
	CHECK(rr_cursor_table_set(t, TOPIC, "a", 3, 5) == RR_ERR_CONFLICT);
	CHECK(rr_cursor_table_find(t, TOPIC, "a")->value == 50);
	CHECK(rr_cursor_table_set(t, TOPIC, "a", 2, 5) == RR_OK);
	CHECK(rr_cursor_table_find(t, TOPIC, "a")->generation == 3);
	CHECK(rr_cursor_table_find(t, TOPIC, "a")->value == 5);

	/* An ack from the old generation is dropped after the SET. */
	CHECK(rr_cursor_table_update(t, TOPIC, "a", 2, 60) == RR_ERR_CONFLICT);
	CHECK(rr_cursor_table_find(t, TOPIC, "a")->value == 5);

	/* A SET on a subscription with no row needs generation 0. */
	CHECK(rr_cursor_table_set(t, TOPIC, "b", 1, 4) == RR_ERR_CONFLICT);
	CHECK(rr_cursor_table_set(t, TOPIC, "b", 0, 4) == RR_OK);
	CHECK(rr_cursor_table_find(t, TOPIC, "b")->generation == 1);
	CHECK(rr_cursor_table_set(t, TOPIC, "c", UINT32_MAX, 4) == RR_ERR_CONFLICT);

	/* Rows stay sorted by topic id and name. */
	CHECK(rr_cursor_table_update(t, 2, "z", 0, 1) == RR_OK);
	CHECK(rr_cursor_table_update(t, TOPIC, "aa", 0, 1) == RR_OK);
	CHECK(rr_cursor_table_count(t) == 4);
	CHECK(rr_cursor_table_row(t, 0)->topic_id == 2);
	CHECK(strcmp(rr_cursor_table_row(t, 1)->name, "a") == 0);
	CHECK(strcmp(rr_cursor_table_row(t, 2)->name, "aa") == 0);
	CHECK(strcmp(rr_cursor_table_row(t, 3)->name, "b") == 0);
	CHECK(rr_cursor_table_row(t, 4) == NULL);

	rr_cursor_table_destroy(t);
	return 0;
}

static int test_table_load(void)
{
	rr_cursor_table_t *t = NULL;
	rr_cursor_t rows[2];

	memset(rows, 0, sizeof(rows));
	rows[0].topic_id = 1;
	snprintf(rows[0].name, sizeof(rows[0].name), "a");
	rows[1].topic_id = 1;
	snprintf(rows[1].name, sizeof(rows[1].name), "b");
	rows[1].generation = 4;
	rows[1].value = 9;

	CHECK(rr_cursor_table_create(&t) == RR_OK);
	CHECK(rr_cursor_table_load(t, rows, 2) == RR_OK);
	CHECK(rr_cursor_table_count(t) == 2 && rr_cursor_table_find(t, 1, "b")->value == 9);
	CHECK(rr_cursor_table_load(t, NULL, 0) == RR_OK && rr_cursor_table_count(t) == 0);

	rr_cursor_t bad[2];

	memcpy(bad, rows, sizeof(bad));
	bad[1] = rows[0];
	CHECK(rr_cursor_table_load(t, bad, 2) == RR_ERR_CORRUPT);
	memcpy(bad, rows, sizeof(bad));
	bad[0] = rows[1];
	bad[1] = rows[0];
	CHECK(rr_cursor_table_load(t, bad, 2) == RR_ERR_CORRUPT);
	memcpy(bad, rows, sizeof(bad));
	bad[0].topic_id = 0;
	CHECK(rr_cursor_table_load(t, bad, 2) == RR_ERR_CORRUPT);
	memcpy(bad, rows, sizeof(bad));
	bad[0].name[0] = ' ';
	CHECK(rr_cursor_table_load(t, bad, 2) == RR_ERR_CORRUPT);
	CHECK(rr_cursor_table_load(t, NULL, 1) == RR_ERR_CORRUPT);

	rr_cursor_table_destroy(t);
	return 0;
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

static rr_segment_t *seg;

/* A topic whose next sequence is 11: the sequences 1 to 10 were assigned. */
static int new_apply(uint64_t applied, rr_apply_t **a)
{
	rr_segment_t *const segs[1] = {seg};
	rr_apply_topic_t t = {TOPIC, 1, segs, 11, NULL, NULL, 0};

	CHECK(rr_apply_create(applied, segment_buf, a) == RR_OK);
	CHECK(rr_apply_add_topic(*a, &t) == RR_OK);
	return 0;
}

static rr_txlog_entry_t entry(uint64_t index, uint8_t op, const rr_cursor_row_t *rows, uint32_t n,
                              uint8_t *buf)
{
	rr_txlog_entry_t e;
	size_t len = RR_CURSOR_HEAD_BYTES;
	size_t used = 0;

	memset(&e, 0, sizeof(e));

	if (rr_cursor_head_encode(op, n, buf) != RR_OK) {
		len = 0;
	}

	for (uint32_t i = 0; len > 0 && i < n; i++) {
		if (rr_cursor_row_encode(op, &rows[i], buf + len, RR_CURSOR_PAYLOAD_MAX_BYTES - len,
		                         &used) != RR_OK) {
			len = 0;
		} else {
			len += used;
		}
	}

	e.index = index;
	e.term = 1;
	e.kind = RR_TXLOG_CURSOR;
	e.group_id = GROUP;
	e.payload = buf;
	e.payload_len = (uint32_t) len;
	return e;
}

static rr_cursor_row_t row(uint32_t topic, const char *name, uint32_t gen, uint32_t expected,
                           uint64_t value)
{
	rr_cursor_row_t r;

	memset(&r, 0, sizeof(r));
	r.topic_id = topic;
	r.generation = gen;
	r.expected_generation = expected;
	r.value = value;
	snprintf(r.name, sizeof(r.name), "%s", name);
	return r;
}

static uint8_t ebuf[RR_CURSOR_PAYLOAD_MAX_BYTES];

static int test_apply_rules(void)
{
	rr_apply_t *a = NULL;
	rr_status_t st = RR_OK;

	CHECK(new_apply(0, &a) == 0);
	CHECK(rr_apply_cursor_result(a, &st) == 0);

	/* One entry with two rows: the second names an unknown topic and is dropped. */
	rr_cursor_row_t rows[3] = {row(TOPIC, "a", 0, 0, 4), row(9, "a", 0, 0, 4),
	                           row(TOPIC, "b", 0, 0, 3)};
	rr_txlog_entry_t e = entry(1, RR_CURSOR_OP_UPDATE, rows, 3, ebuf);

	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_cursor_table_count(rr_apply_cursors(a)) == 2);
	CHECK(rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "a")->value == 4);
	CHECK(rr_cursor_table_find(rr_apply_cursors(a), 9, "a") == NULL);

	/* A value at or above the next sequence was never assigned: dropped. The last one is fine. */
	rows[0] = row(TOPIC, "a", 0, 0, 11);
	rows[1] = row(TOPIC, "b", 0, 0, 10);
	e = entry(2, RR_CURSOR_OP_UPDATE, rows, 2, ebuf);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "a")->value == 4);
	CHECK(rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "b")->value == 10);

	/* A SEEK back: SET moves the value down and raises the generation. */
	rows[0] = row(TOPIC, "b", 1, 0, 2);
	e = entry(3, RR_CURSOR_OP_SET, rows, 1, ebuf);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_cursor_result(a, &st) == 3 && st == RR_OK);
	CHECK(rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "b")->generation == 1);
	CHECK(rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "b")->value == 2);

	/* An ack of the old generation that was in flight is dropped. */
	rows[0] = row(TOPIC, "b", 0, 0, 9);
	e = entry(4, RR_CURSOR_OP_UPDATE, rows, 1, ebuf);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "b")->value == 2);

	/* Two SEEKs that raced with the same expected generation: the second one loses. */
	rows[0] = row(TOPIC, "b", 2, 1, 6);
	e = entry(5, RR_CURSOR_OP_SET, rows, 1, ebuf);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_cursor_result(a, &st) == 5 && st == RR_OK);
	rows[0] = row(TOPIC, "b", 2, 1, 8);
	e = entry(6, RR_CURSOR_OP_SET, rows, 1, ebuf);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_cursor_result(a, &st) == 6 && st == RR_ERR_CONFLICT);
	CHECK(rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "b")->value == 6);

	/* A SET for an unknown topic, and one above the last sequence, change nothing. */
	rows[0] = row(9, "b", 1, 0, 1);
	e = entry(7, RR_CURSOR_OP_SET, rows, 1, ebuf);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_cursor_result(a, &st) == 7 && st == RR_ERR_NOT_FOUND);
	rows[0] = row(TOPIC, "b", 3, 2, 11);
	e = entry(8, RR_CURSOR_OP_SET, rows, 1, ebuf);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_cursor_result(a, &st) == 8 && st == RR_ERR_INVALID);
	CHECK(rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "b")->generation == 2);

	/* A bad payload stops the apply for good. */
	rows[0] = row(TOPIC, "b", 0, 0, 1);
	e = entry(9, RR_CURSOR_OP_UPDATE, rows, 1, ebuf);
	e.payload_len--;
	CHECK(rr_apply_entry(a, &e) == RR_ERR_CORRUPT);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_IO);

	rr_apply_destroy(a);
	return 0;
}

static int test_checkpoint(void)
{
	rr_apply_t *a = NULL;
	rr_apply_t *b = NULL;
	rr_meta_t m;
	rr_meta_t loaded;

	CHECK(new_apply(0, &a) == 0);

	rr_cursor_row_t rows[2] = {row(TOPIC, "billing", 0, 0, 7), row(TOPIC, "audit", 0, 0, 3)};
	rr_txlog_entry_t e = entry(1, RR_CURSOR_OP_UPDATE, rows, 2, ebuf);

	CHECK(rr_apply_entry(a, &e) == RR_OK);
	rows[0] = row(TOPIC, "audit", 1, 0, 1);
	e = entry(2, RR_CURSOR_OP_SET, rows, 1, ebuf);
	CHECK(rr_apply_entry(a, &e) == RR_OK);

	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK);
	CHECK(m.cursor_count == 2 && m.applied_index == 2);
	CHECK(rr_meta_save(DIR_NAME, &m) == RR_OK);
	CHECK(rr_meta_load(DIR_NAME, GROUP, &loaded) == RR_OK);
	CHECK(loaded.cursor_count == 2);
	CHECK(strcmp(loaded.cursors[0].name, "audit") == 0 && loaded.cursors[0].generation == 1);
	CHECK(loaded.cursors[0].value == 1 && loaded.cursors[1].value == 7);

	/* A restart seeds the table from the checkpoint and keeps applying. */
	CHECK(new_apply(loaded.applied_index, &b) == 0);

	rr_cursor_t seed[2];

	for (size_t i = 0; i < 2; i++) {
		memset(&seed[i], 0, sizeof(seed[i]));
		seed[i].topic_id = loaded.cursors[i].topic_id;
		seed[i].generation = loaded.cursors[i].generation;
		seed[i].value = loaded.cursors[i].value;
		memcpy(seed[i].name, loaded.cursors[i].name, sizeof(seed[i].name));
	}

	CHECK(rr_apply_cursor_load(b, seed, 2) == RR_OK);
	rows[0] = row(TOPIC, "audit", 0, 0, 9);
	e = entry(3, RR_CURSOR_OP_UPDATE, rows, 1, ebuf);
	CHECK(rr_apply_entry(b, &e) == RR_OK);
	CHECK(rr_cursor_table_find(rr_apply_cursors(b), TOPIC, "audit")->value == 1);
	rows[0] = row(TOPIC, "audit", 1, 0, 9);
	e = entry(4, RR_CURSOR_OP_UPDATE, rows, 1, ebuf);
	CHECK(rr_apply_entry(b, &e) == RR_OK);
	CHECK(rr_cursor_table_find(rr_apply_cursors(b), TOPIC, "audit")->value == 9);

	rr_meta_free(&m);
	rr_meta_free(&loaded);
	rr_apply_destroy(a);
	rr_apply_destroy(b);
	return 0;
}

static int test_meta_rejects(void)
{
	rr_meta_t m;
	rr_meta_cursor_t rows[2];

	rr_meta_init(&m, GROUP);
	memset(rows, 0, sizeof(rows));
	rows[0].topic_id = 1;
	snprintf(rows[0].name, sizeof(rows[0].name), "b");
	rows[1].topic_id = 1;
	snprintf(rows[1].name, sizeof(rows[1].name), "a");

	CHECK(rr_meta_set_cursors(&m, rows, 2) == RR_ERR_INVALID);
	snprintf(rows[1].name, sizeof(rows[1].name), "c");
	CHECK(rr_meta_set_cursors(&m, rows, 2) == RR_OK && m.cursor_count == 2);
	rows[1].topic_id = 0;
	CHECK(rr_meta_set_cursors(&m, rows, 2) == RR_ERR_INVALID && m.cursor_count == 2);
	CHECK(rr_meta_set_cursors(&m, NULL, 1) == RR_ERR_INVALID);
	CHECK(rr_meta_set_cursors(&m, NULL, 0) == RR_OK && m.cursor_count == 0);

	rr_meta_free(&m);
	return 0;
}

int main(void)
{
	if (test_table_merge() != 0 || test_table_load() != 0 || test_meta_rejects() != 0) {
		return 1;
	}

	clean();

	if (rr_dir_create_all(DIR_NAME) != RR_OK) {
		return 1;
	}

	rr_segment_config_t cfg = {0};
	char path[128];

	snprintf(path, sizeof(path), "%s/seg-0.prt", DIR_NAME);
	cfg.path = path;
	cfg.group_id = GROUP;
	cfg.segment_id = 0;
	cfg.partition_map_version = 1;

	if (rr_segment_create(&cfg, &seg) != RR_OK) {
		return 1;
	}

	int rc = test_apply_rules() || test_checkpoint();

	rr_segment_close(seg);
	clean();

	if (rc == 0) {
		puts("cursor: ok");
	}

	return rc;
}
