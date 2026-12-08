/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/format/cursor.h"
#include "ratchet/format/lease.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/metafile.h"
#include "ratchet/storage/segment.h"
#include "ratchet/txn/apply.h"
#include "ratchet/txn/cursor.h"
#include "ratchet/txn/lease.h"

static uint8_t segment_buf[RR_SEGMENT_BUF_BYTES];

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR_NAME "test_lease.d"
#define GROUP 3u
#define TOPIC 5u

static int test_table(void)
{
	rr_lease_table_t *t = NULL;
	const rr_lease_t *l = NULL;

	CHECK(rr_lease_table_create(&t) == RR_OK);
	CHECK(rr_lease_table_count(t) == 0 && rr_lease_table_find(t, TOPIC, "a") == NULL);

	/* Rows stay sorted by topic id and name. */
	CHECK(rr_lease_table_assign(t, 7, "b", 2, 20) == RR_OK);
	CHECK(rr_lease_table_assign(t, TOPIC, "b", 1, 10) == RR_OK);
	CHECK(rr_lease_table_assign(t, TOPIC, "a", 3, 30) == RR_OK);
	CHECK(rr_lease_table_count(t) == 3);
	CHECK(rr_lease_table_row(t, 0)->topic_id == TOPIC &&
	      strcmp(rr_lease_table_row(t, 0)->name, "a") == 0);
	CHECK(strcmp(rr_lease_table_row(t, 1)->name, "b") == 0 &&
	      rr_lease_table_row(t, 2)->topic_id == 7);
	CHECK(rr_lease_table_row(t, 3) == NULL);

	/* A new owner replaces the old one. */
	CHECK(rr_lease_table_assign(t, TOPIC, "b", 2, 99) == RR_OK);
	l = rr_lease_table_find(t, TOPIC, "b");
	CHECK(l != NULL && l->owner_node == 2 && l->owner_session == 99 &&
	      rr_lease_table_count(t) == 3);

	/* A release needs the owner to match, node and session both. */
	CHECK(rr_lease_table_release(t, TOPIC, "b", 1, 10) == RR_ERR_CONFLICT);
	CHECK(rr_lease_table_release(t, TOPIC, "b", 2, 98) == RR_ERR_CONFLICT);
	CHECK(rr_lease_table_release(t, TOPIC, "b", 3, 99) == RR_ERR_CONFLICT);
	CHECK(rr_lease_table_count(t) == 3);
	CHECK(rr_lease_table_release(t, TOPIC, "b", 2, 99) == RR_OK);
	CHECK(rr_lease_table_find(t, TOPIC, "b") == NULL && rr_lease_table_count(t) == 2);
	CHECK(rr_lease_table_release(t, TOPIC, "b", 2, 99) == RR_ERR_NOT_FOUND);
	CHECK(rr_lease_table_row(t, 1)->topic_id == 7);

	rr_lease_table_destroy(t);
	return 0;
}

static int test_table_load(void)
{
	rr_lease_table_t *t = NULL;
	rr_lease_t rows[2];
	rr_lease_t bad[2];

	memset(rows, 0, sizeof(rows));
	rows[0].topic_id = 1;
	rows[0].owner_node = 1;
	rows[0].owner_session = 5;
	snprintf(rows[0].name, sizeof(rows[0].name), "a");
	rows[1] = rows[0];
	snprintf(rows[1].name, sizeof(rows[1].name), "b");

	CHECK(rr_lease_table_create(&t) == RR_OK);
	CHECK(rr_lease_table_load(t, rows, 2) == RR_OK && rr_lease_table_count(t) == 2);
	CHECK(rr_lease_table_rows(t) != NULL && rr_lease_table_find(t, 1, "b")->owner_session == 5);
	CHECK(rr_lease_table_load(t, NULL, 0) == RR_OK && rr_lease_table_count(t) == 0);

	memcpy(bad, rows, sizeof(bad));
	bad[1] = rows[0];
	CHECK(rr_lease_table_load(t, bad, 2) == RR_ERR_CORRUPT);
	memcpy(bad, rows, sizeof(bad));
	bad[0] = rows[1];
	bad[1] = rows[0];
	CHECK(rr_lease_table_load(t, bad, 2) == RR_ERR_CORRUPT);
	memcpy(bad, rows, sizeof(bad));
	bad[0].topic_id = 0;
	CHECK(rr_lease_table_load(t, bad, 2) == RR_ERR_CORRUPT);
	memcpy(bad, rows, sizeof(bad));
	bad[0].owner_node = 0;
	CHECK(rr_lease_table_load(t, bad, 2) == RR_ERR_CORRUPT);
	memcpy(bad, rows, sizeof(bad));
	bad[1].owner_session = 0;
	CHECK(rr_lease_table_load(t, bad, 2) == RR_ERR_CORRUPT);
	memcpy(bad, rows, sizeof(bad));
	bad[0].name[0] = ' ';
	CHECK(rr_lease_table_load(t, bad, 2) == RR_ERR_CORRUPT);
	CHECK(rr_lease_table_load(t, NULL, 1) == RR_ERR_CORRUPT);

	rr_lease_table_destroy(t);
	return 0;
}

static int test_bump(void)
{
	rr_cursor_table_t *t = NULL;

	CHECK(rr_cursor_table_create(&t) == RR_OK);

	/* A subscription with no row has generation 0: the bump makes the row, at value 0. */
	CHECK(rr_cursor_table_bump(t, TOPIC, "a", 1) == RR_ERR_CONFLICT);
	CHECK(rr_cursor_table_bump(t, TOPIC, "a", 0) == RR_OK);
	CHECK(rr_cursor_table_find(t, TOPIC, "a")->generation == 1);
	CHECK(rr_cursor_table_find(t, TOPIC, "a")->value == 0);

	/* A bump keeps the value and fences with the next generation. */
	CHECK(rr_cursor_table_update(t, TOPIC, "a", 1, 8) == RR_OK);
	CHECK(rr_cursor_table_bump(t, TOPIC, "a", 0) == RR_ERR_CONFLICT);
	CHECK(rr_cursor_table_bump(t, TOPIC, "a", 1) == RR_OK);
	CHECK(rr_cursor_table_find(t, TOPIC, "a")->generation == 2);
	CHECK(rr_cursor_table_find(t, TOPIC, "a")->value == 8);
	CHECK(rr_cursor_table_update(t, TOPIC, "a", 1, 9) == RR_ERR_CONFLICT);
	CHECK(rr_cursor_table_bump(t, TOPIC, "a", UINT32_MAX) == RR_ERR_CONFLICT);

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

static int new_apply(uint64_t applied, rr_apply_t **a)
{
	rr_segment_t *const segs[1] = {seg};
	rr_apply_topic_t t = {TOPIC, 1, segs, 11, NULL, NULL, 0};

	CHECK(rr_apply_create(applied, segment_buf, a) == RR_OK);
	CHECK(rr_apply_add_topic(*a, &t) == RR_OK);
	return 0;
}

static uint8_t ebuf[RR_LEASE_PAYLOAD_MAX_BYTES];

static rr_lease_row_t row(uint32_t topic, const char *name, uint32_t expected, uint32_t node,
                          uint64_t session)
{
	rr_lease_row_t r;

	memset(&r, 0, sizeof(r));
	r.topic_id = topic;
	r.expected_generation = expected;
	r.owner_node = node;
	r.owner_session = session;
	snprintf(r.name, sizeof(r.name), "%s", name);
	return r;
}

static rr_txlog_entry_t lease_entry(uint64_t index, uint8_t op, const rr_lease_row_t *rows,
                                    uint32_t n)
{
	rr_txlog_entry_t e;
	size_t len = RR_LEASE_HEAD_BYTES;
	size_t used = 0;

	memset(&e, 0, sizeof(e));

	if (rr_lease_head_encode(op, n, ebuf) != RR_OK) {
		len = 0;
	}

	for (uint32_t i = 0; len > 0 && i < n; i++) {
		if (rr_lease_row_encode(op, &rows[i], ebuf + len, sizeof(ebuf) - len, &used) != RR_OK) {
			len = 0;
		} else {
			len += used;
		}
	}

	e.index = index;
	e.term = 1;
	e.kind = RR_TXLOG_LEASE;
	e.group_id = GROUP;
	e.payload = ebuf;
	e.payload_len = (uint32_t) len;
	return e;
}

static rr_txlog_entry_t cursor_entry(uint64_t index, uint32_t gen, uint64_t value)
{
	static uint8_t cbuf[RR_CURSOR_HEAD_BYTES + RR_CURSOR_ROW_FIXED_BYTES + 8];
	rr_cursor_row_t r;
	rr_txlog_entry_t e;
	size_t used = 0;

	memset(&r, 0, sizeof(r));
	memset(&e, 0, sizeof(e));
	r.topic_id = TOPIC;
	r.generation = gen;
	r.value = value;
	snprintf(r.name, sizeof(r.name), "a");
	rr_cursor_head_encode(RR_CURSOR_OP_UPDATE, 1, cbuf);
	rr_cursor_row_encode(RR_CURSOR_OP_UPDATE, &r, cbuf + RR_CURSOR_HEAD_BYTES,
	                     sizeof(cbuf) - RR_CURSOR_HEAD_BYTES, &used);
	e.index = index;
	e.term = 1;
	e.kind = RR_TXLOG_CURSOR;
	e.group_id = GROUP;
	e.payload = cbuf;
	e.payload_len = (uint32_t) (RR_CURSOR_HEAD_BYTES + used);
	return e;
}

/* A row with the fence flag, which names the generation that it bumps. */
static rr_lease_row_t frow(uint32_t topic, const char *name, uint32_t expected, uint32_t node,
                           uint64_t session)
{
	rr_lease_row_t r = row(topic, name, expected, node, session);

	r.fence = 1;
	return r;
}

static int test_apply_rules(void)
{
	rr_apply_t *a = NULL;
	const rr_lease_t *l = NULL;
	const rr_cursor_t *c = NULL;

	CHECK(new_apply(0, &a) == 0);
	CHECK(rr_apply_lease_epoch(a) == 0);

	/* A first ASSIGN names the owner and leaves the generation alone: no cursor row appears. */
	rr_lease_row_t rows[3] = {row(TOPIC, "a", 0, 2, 40), row(9, "a", 0, 2, 40),
	                          row(TOPIC, "b", 0, 3, 41)};
	rr_txlog_entry_t e = lease_entry(1, RR_LEASE_OP_ASSIGN, rows, 3);

	/* The second row names an unknown topic and is dropped. */
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_lease_epoch(a) == 1);
	CHECK(rr_lease_table_count(rr_apply_leases(a)) == 2);
	l = rr_lease_table_find(rr_apply_leases(a), TOPIC, "a");
	CHECK(l != NULL && l->owner_node == 2 && l->owner_session == 40);
	CHECK(rr_lease_table_find(rr_apply_leases(a), 9, "a") == NULL);
	CHECK(rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "a") == NULL);

	/* A hand-off after a release replaces the owner and keeps the generation and the cursor. */
	e = cursor_entry(2, 0, 6);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	rows[0] = row(TOPIC, "a", 0, 4, 50);
	e = lease_entry(3, RR_LEASE_OP_ASSIGN, rows, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	l = rr_lease_table_find(rr_apply_leases(a), TOPIC, "a");
	CHECK(l->owner_node == 4 && l->owner_session == 50);
	c = rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "a");
	CHECK(c->generation == 0 && c->value == 6);

	/* A fenced ASSIGN bumps the generation and keeps the value. */
	rows[0] = frow(TOPIC, "a", 0, 5, 60);
	e = lease_entry(4, RR_LEASE_OP_ASSIGN, rows, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	l = rr_lease_table_find(rr_apply_leases(a), TOPIC, "a");
	CHECK(l->owner_node == 5 && l->owner_session == 60);
	c = rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "a");
	CHECK(c->generation == 1 && c->value == 6);

	/* The old owner's ack at generation 0 is dropped: it is fenced. */
	e = cursor_entry(5, 0, 9);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "a")->value == 6);

	/* A fenced ASSIGN with a stale expected generation changes nothing: the owner stays. */
	rows[0] = frow(TOPIC, "a", 0, 6, 70);
	e = lease_entry(6, RR_LEASE_OP_ASSIGN, rows, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	l = rr_lease_table_find(rr_apply_leases(a), TOPIC, "a");
	CHECK(l->owner_node == 5);
	CHECK(rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "a")->generation == 1);

	/* Naming the owner that holds the role is a no-op, even with a fence: it does not fence itself.
	 */
	rows[0] = frow(TOPIC, "a", 1, 5, 60);
	e = lease_entry(7, RR_LEASE_OP_ASSIGN, rows, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "a")->generation == 1);
	CHECK(rr_lease_table_find(rr_apply_leases(a), TOPIC, "a")->owner_session == 60);

	/* A RELEASE by someone who is not the owner changes nothing. By the owner, it clears. */
	rows[0] = row(TOPIC, "a", 0, 2, 40);
	e = lease_entry(8, RR_LEASE_OP_RELEASE, rows, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_lease_table_find(rr_apply_leases(a), TOPIC, "a") != NULL);
	rows[0] = row(TOPIC, "a", 0, 5, 60);
	e = lease_entry(9, RR_LEASE_OP_RELEASE, rows, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_lease_table_find(rr_apply_leases(a), TOPIC, "a") == NULL);
	CHECK(rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "a")->generation == 1);

	/* A RELEASE of a lease that is gone, or for an unknown topic, is a no-op. */
	e = lease_entry(10, RR_LEASE_OP_RELEASE, rows, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	rows[0] = row(9, "a", 0, 4, 50);
	e = lease_entry(11, RR_LEASE_OP_RELEASE, rows, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_lease_epoch(a) == 9);

	/* A fenced RELEASE by someone who is not the owner changes nothing, the generation included. */
	rows[0] = row(TOPIC, "a", 0, 7, 80);
	e = lease_entry(12, RR_LEASE_OP_ASSIGN, rows, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	rows[0] = frow(TOPIC, "a", 1, 2, 40);
	e = lease_entry(13, RR_LEASE_OP_RELEASE, rows, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_lease_table_find(rr_apply_leases(a), TOPIC, "a")->owner_node == 7);
	CHECK(rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "a")->generation == 1);

	/* The owner's node with another session is not the owner either. */
	rows[0] = frow(TOPIC, "a", 1, 7, 81);
	e = lease_entry(14, RR_LEASE_OP_RELEASE, rows, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_lease_table_find(rr_apply_leases(a), TOPIC, "a")->owner_session == 80);
	CHECK(rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "a")->generation == 1);

	/* With a stale expected generation the owner keeps the role. */
	rows[0] = frow(TOPIC, "a", 0, 7, 80);
	e = lease_entry(15, RR_LEASE_OP_RELEASE, rows, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_lease_table_find(rr_apply_leases(a), TOPIC, "a") != NULL);
	CHECK(rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "a")->generation == 1);

	/* A fenced RELEASE by the owner clears the role, bumps the generation and keeps the value. */
	rows[0] = frow(TOPIC, "a", 1, 7, 80);
	e = lease_entry(16, RR_LEASE_OP_RELEASE, rows, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_lease_table_find(rr_apply_leases(a), TOPIC, "a") == NULL);
	c = rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "a");
	CHECK(c->generation == 2 && c->value == 6);

	/* The released owner's ack at generation 1 is dropped: it is fenced. */
	e = cursor_entry(17, 1, 9);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_cursor_table_find(rr_apply_cursors(a), TOPIC, "a")->value == 6);

	/* A bad payload stops the apply for good. */
	rows[0] = row(TOPIC, "a", 0, 4, 50);
	e = lease_entry(18, RR_LEASE_OP_ASSIGN, rows, 1);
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

	rr_lease_row_t rows[2] = {row(TOPIC, "billing", 0, 2, 40), row(TOPIC, "audit", 0, 3, 41)};
	rr_txlog_entry_t e = lease_entry(1, RR_LEASE_OP_ASSIGN, rows, 2);

	CHECK(rr_apply_entry(a, &e) == RR_OK);

	/* A fenced takeover of "audit" leaves a cursor row at generation 1. */
	rows[0] = frow(TOPIC, "audit", 0, 4, 44);
	e = lease_entry(2, RR_LEASE_OP_ASSIGN, rows, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);

	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK);
	CHECK(m.lease_count == 2 && m.applied_index == 2);
	CHECK(rr_meta_save(DIR_NAME, &m) == RR_OK);
	CHECK(rr_meta_load(DIR_NAME, GROUP, &loaded) == RR_OK);
	CHECK(loaded.lease_count == 2);
	CHECK(strcmp(loaded.leases[0].name, "audit") == 0 && loaded.leases[0].owner_node == 4);
	CHECK(loaded.leases[0].owner_session == 44 && loaded.leases[1].owner_session == 40);
	CHECK(loaded.cursor_count == 1 && loaded.cursors[0].generation == 1);

	/* A restart seeds both tables, and a fenced takeover then needs the saved generation. */
	CHECK(new_apply(loaded.applied_index, &b) == 0);

	rr_lease_t seed[2];
	rr_cursor_t cseed[1];

	for (size_t i = 0; i < 2; i++) {
		memset(&seed[i], 0, sizeof(seed[i]));
		seed[i].topic_id = loaded.leases[i].topic_id;
		seed[i].owner_node = loaded.leases[i].owner_node;
		seed[i].owner_session = loaded.leases[i].owner_session;
		memcpy(seed[i].name, loaded.leases[i].name, sizeof(seed[i].name));
	}

	memset(&cseed[0], 0, sizeof(cseed[0]));
	cseed[0].topic_id = loaded.cursors[0].topic_id;
	cseed[0].generation = loaded.cursors[0].generation;
	cseed[0].value = loaded.cursors[0].value;
	memcpy(cseed[0].name, loaded.cursors[0].name, sizeof(cseed[0].name));

	CHECK(rr_apply_lease_load(b, seed, 2) == RR_OK);
	CHECK(rr_apply_cursor_load(b, cseed, 1) == RR_OK);
	rows[0] = frow(TOPIC, "audit", 0, 7, 70);
	e = lease_entry(3, RR_LEASE_OP_ASSIGN, rows, 1);
	CHECK(rr_apply_entry(b, &e) == RR_OK);
	CHECK(rr_lease_table_find(rr_apply_leases(b), TOPIC, "audit")->owner_node == 4);
	rows[0] = frow(TOPIC, "audit", 1, 7, 70);
	e = lease_entry(4, RR_LEASE_OP_ASSIGN, rows, 1);
	CHECK(rr_apply_entry(b, &e) == RR_OK);
	CHECK(rr_lease_table_find(rr_apply_leases(b), TOPIC, "audit")->owner_node == 7);
	CHECK(rr_cursor_table_find(rr_apply_cursors(b), TOPIC, "audit")->generation == 2);

	rr_meta_free(&m);
	rr_meta_free(&loaded);
	rr_apply_destroy(a);
	rr_apply_destroy(b);
	return 0;
}

static int test_meta_rejects(void)
{
	rr_meta_t m;
	rr_meta_lease_t rows[2];

	rr_meta_init(&m, GROUP);
	memset(rows, 0, sizeof(rows));
	rows[0].topic_id = 1;
	rows[0].owner_node = 1;
	rows[0].owner_session = 1;
	snprintf(rows[0].name, sizeof(rows[0].name), "b");
	rows[1] = rows[0];
	snprintf(rows[1].name, sizeof(rows[1].name), "a");

	CHECK(rr_meta_set_leases(&m, rows, 2) == RR_ERR_INVALID);
	snprintf(rows[1].name, sizeof(rows[1].name), "c");
	CHECK(rr_meta_set_leases(&m, rows, 2) == RR_OK && m.lease_count == 2);
	rows[1].owner_node = 0;
	CHECK(rr_meta_set_leases(&m, rows, 2) == RR_ERR_INVALID && m.lease_count == 2);
	rows[1].owner_node = 1;
	rows[1].owner_session = 0;
	CHECK(rr_meta_set_leases(&m, rows, 2) == RR_ERR_INVALID);
	rows[1].owner_session = 1;
	rows[1].topic_id = 0;
	CHECK(rr_meta_set_leases(&m, rows, 2) == RR_ERR_INVALID);
	CHECK(rr_meta_set_leases(&m, NULL, 1) == RR_ERR_INVALID);
	CHECK(rr_meta_set_leases(&m, NULL, 0) == RR_OK && m.lease_count == 0);

	rr_meta_free(&m);
	return 0;
}

int main(void)
{
	if (test_table() != 0 || test_table_load() != 0 || test_bump() != 0 ||
	    test_meta_rejects() != 0) {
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
		puts("lease: ok");
	}

	return rc;
}
