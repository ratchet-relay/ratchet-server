#include <stdio.h>
#include <string.h>

#include "format/detach_payload.h"
#include "format/topic_payload.h"
#include "format/txn_payload.h"
#include "platform/dir.h"
#include "platform/file.h"
#include "storage/metafile.h"
#include "storage/segment.h"
#include "txn/apply.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR_NAME "test_apply_topic.d"
#define GROUP 3u
#define SEGS_MAX 16u

static rr_segment_t *open_segs[SEGS_MAX];
static size_t open_count;
static int fail_open; /* 1: open_topic returns RR_ERR_IO */
static int open_calls;

static rr_status_t unlink_visit(const char *name, void *ctx)
{
	char path[256];

	(void) ctx;
	snprintf(path, sizeof(path), "%s/%s", DIR_NAME, name);
	return rr_file_unlink(path);
}

static void close_all(void)
{
	for (size_t i = 0; i < open_count; i++) {
		rr_segment_close(open_segs[i]);
	}

	open_count = 0;
}

static void clean(void)
{
	close_all();

	if (rr_dir_list(DIR_NAME, unlink_visit, NULL) == RR_OK) {
		rr_dir_remove(DIR_NAME);
	}
}

/* Open the file of each partition, or create it: the same contract as the server's ops. */
static rr_status_t fake_open(void *ctx, const rr_topic_def_t *def, rr_segment_t **segments)
{
	(void) ctx;
	open_calls++;

	if (fail_open) {
		return RR_ERR_IO;
	}

	for (uint32_t p = 0; p < def->partition_count; p++) {
		char path[128];
		rr_segment_t *seg = NULL;

		snprintf(path, sizeof(path), "%s/t%u-p%u.rrs", DIR_NAME, (unsigned) def->topic_id,
		         (unsigned) p);

		rr_status_t st = rr_segment_open(path, 0, NULL, &seg);

		if (st == RR_ERR_NOT_FOUND) {
			rr_segment_config_t cfg = {0};

			cfg.path = path;
			cfg.group_id = GROUP;
			cfg.segment_id = p;
			cfg.partition_map_version = 1;
			st = rr_segment_create(&cfg, &seg);
		}

		if (st != RR_OK || open_count == SEGS_MAX) {
			return RR_ERR_IO;
		}

		open_segs[open_count++] = seg;
		segments[p] = seg;
	}

	return RR_OK;
}

static int roll_calls;
static int fail_roll; /* 1: roll returns RR_ERR_IO */

/* The server's contract: sync the old writer, make the next file, take over the old writer. */
static rr_status_t fake_roll(void *ctx, const rr_topic_def_t *def, uint32_t part, rr_segment_t *old,
                             rr_segment_t **fresh)
{
	(void) ctx;
	roll_calls++;

	if (fail_roll || rr_segment_sync(old) != RR_OK) {
		return RR_ERR_IO;
	}

	char path[128];
	rr_segment_t *seg = NULL;
	rr_segment_config_t cfg = {0};
	uint64_t base = rr_segment_next_offset(old);

	snprintf(path, sizeof(path), "%s/t%u-p%u-%llu.rrs", DIR_NAME, (unsigned) def->topic_id,
	         (unsigned) part, (unsigned long long) base);
	cfg.path = path;
	cfg.group_id = GROUP;
	cfg.segment_id = part;
	cfg.base_offset = base;
	cfg.partition_map_version = 1;

	if (rr_segment_create(&cfg, &seg) != RR_OK) {
		return RR_ERR_IO;
	}

	for (size_t i = 0; i < open_count; i++) {
		if (open_segs[i] == old) {
			open_segs[i] = seg;
		}
	}

	rr_segment_close(old);
	*fresh = seg;
	return RR_OK;
}

#define DETACH_CALLS_MAX 8u

typedef struct detach_call {
	uint32_t topic_id;
	uint32_t part;
	uint64_t floor;
} detach_call_t;

static detach_call_t detach_calls[DETACH_CALLS_MAX];
static unsigned detach_count;
static int fail_detach; /* 1: detach returns RR_ERR_IO */

static rr_status_t fake_detach(void *ctx, const rr_topic_def_t *def, uint32_t part, uint64_t floor)
{
	(void) ctx;

	if (detach_count < DETACH_CALLS_MAX) {
		detach_calls[detach_count] = (detach_call_t) {def->topic_id, part, floor};
	}

	detach_count++;
	return fail_detach ? RR_ERR_IO : RR_OK;
}

static rr_topic_def_t make_def(uint32_t id, uint32_t parts, const char *name)
{
	rr_topic_def_t d;

	memset(&d, 0, sizeof(d));
	d.topic_id = id;
	d.partition_count = parts;
	d.max_message_bytes = 1u << 20;
	d.segment_bytes = 1ull << 30;
	snprintf(d.name, sizeof(d.name), "%s", name);
	return d;
}

static uint8_t pay[RR_TOPIC_PAYLOAD_MAX_BYTES];

static rr_txlog_entry_t topic_entry(uint64_t index, const rr_topic_def_t *d)
{
	size_t len = 0;
	rr_txlog_entry_t e = {0};

	if (rr_topic_payload_encode(d, pay, &len) != RR_OK) {
		len = 0;
	}

	e.index = index;
	e.term = 1;
	e.kind = RR_TXLOG_TOPIC_CREATE;
	e.group_id = GROUP;
	e.payload = pay;
	e.payload_len = (uint32_t) len;
	return e;
}

static uint8_t commit_buf[256];

static rr_txlog_entry_t commit_entry(uint64_t index, uint32_t topic_id)
{
	static const uint8_t value[1] = {9};
	rr_txn_msg_t m;
	size_t len = 0;
	rr_txlog_entry_t e = {0};

	memset(&m, 0, sizeof(m));
	m.topic_id = topic_id;
	memset(m.rec.idem_key, 5, RR_IDEM_KEY_BYTES);
	m.rec.value = value;
	m.rec.value_len = 1;

	rr_txn_payload_t p = {1, 1, 1000u * index, &m, 1};

	if (rr_txn_payload_encode(&p, commit_buf, sizeof(commit_buf), &len) != RR_OK) {
		len = 0;
	}

	e.index = index;
	e.term = 1;
	e.kind = RR_TXLOG_COMMIT;
	e.group_id = GROUP;
	e.payload = commit_buf;
	e.payload_len = (uint32_t) len;
	return e;
}

static int new_apply(rr_apply_t **a, int with_ops)
{
	rr_apply_topic_ops_t ops = {.open_topic = fake_open, .ctx = NULL};

	clean();
	CHECK(rr_dir_create(DIR_NAME) == RR_OK);
	CHECK(rr_apply_create(0, a) == RR_OK);

	if (with_ops) {
		rr_apply_set_topic_ops(*a, &ops);
	}

	fail_open = 0;
	open_calls = 0;
	return 0;
}

static int test_create_and_commit(void)
{
	rr_apply_t *a;

	CHECK(new_apply(&a, 1) == 0);
	CHECK(rr_apply_next_topic_id(a) == 1);

	rr_topic_def_t d = make_def(1, 2, "orders");
	rr_txlog_entry_t e = topic_entry(1, &d);

	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_applied_index(a) == 1 && open_calls == 1 && open_count == 2);
	CHECK(rr_apply_next_topic_id(a) == 2);

	uint32_t id = 0;
	uint64_t seq = 0;

	CHECK(rr_apply_find_topic_name(a, "orders", &id) == RR_OK && id == 1);
	CHECK(rr_apply_find_topic_name(a, "other", &id) == RR_ERR_NOT_FOUND);
	CHECK(rr_apply_topic_next_seq(a, 1, &seq) == RR_OK && seq == 1);

	rr_txlog_entry_t c = commit_entry(2, 1);

	CHECK(rr_apply_entry(a, &c) == RR_OK);
	CHECK(rr_apply_topic_next_seq(a, 1, &seq) == RR_OK && seq == 2);

	rr_topic_def_t d2 = make_def(5, 1, "payments");

	e = topic_entry(3, &d2);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_next_topic_id(a) == 6);

	rr_apply_destroy(a);
	clean();
	return 0;
}

/* A repeat of an id or a name is a no-op on every node, never a fatal error. */
static int test_duplicates(void)
{
	rr_apply_t *a;

	CHECK(new_apply(&a, 1) == 0);

	rr_topic_def_t d = make_def(1, 1, "orders");
	rr_txlog_entry_t e = topic_entry(1, &d);

	CHECK(rr_apply_entry(a, &e) == RR_OK);

	rr_topic_def_t same_id = make_def(1, 1, "other");

	e = topic_entry(2, &same_id);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_applied_index(a) == 2);

	rr_topic_def_t same_name = make_def(2, 1, "orders");

	e = topic_entry(3, &same_name);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_applied_index(a) == 3);

	uint32_t id = 0;

	CHECK(open_calls == 1 && rr_apply_next_topic_id(a) == 2);
	CHECK(rr_apply_find_topic_name(a, "other", &id) == RR_ERR_NOT_FOUND);

	rr_txlog_entry_t c = commit_entry(4, 1);

	CHECK(rr_apply_entry(a, &c) == RR_OK);

	rr_apply_destroy(a);
	clean();
	return 0;
}

/* An id at or below the mark is never used again, also when no topic holds it. */
static int test_id_mark(void)
{
	rr_apply_t *a;

	CHECK(new_apply(&a, 1) == 0);
	rr_apply_set_topic_id_hwm(a, 5);
	CHECK(rr_apply_topic_id_hwm(a) == 5 && rr_apply_next_topic_id(a) == 6);
	rr_apply_set_topic_id_hwm(a, 2);
	CHECK(rr_apply_topic_id_hwm(a) == 5);

	rr_topic_def_t old = make_def(3, 1, "old");
	rr_txlog_entry_t e = topic_entry(1, &old);

	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_applied_index(a) == 1);

	uint32_t id = 0;

	CHECK(open_calls == 0 && rr_apply_find_topic_name(a, "old", &id) == RR_ERR_NOT_FOUND);

	rr_topic_def_t next = make_def(6, 1, "next");

	e = topic_entry(2, &next);
	CHECK(rr_apply_entry(a, &e) == RR_OK && open_calls == 1);
	CHECK(rr_apply_next_topic_id(a) == 7);

	rr_meta_t m;

	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK && m.topic_id_hwm == 6);
	rr_meta_free(&m);

	rr_apply_set_topic_id_hwm(a, UINT32_MAX);
	CHECK(rr_apply_next_topic_id(a) == 0);

	rr_apply_destroy(a);
	clean();
	return 0;
}

static int test_checkpoint_keeps_config(void)
{
	rr_apply_t *a;

	CHECK(new_apply(&a, 1) == 0);

	rr_topic_def_t d = make_def(1, 2, "orders");

	d.encrypted = 0;
	d.max_message_bytes = 4096;
	d.segment_bytes = 65536;

	rr_txlog_entry_t e = topic_entry(1, &d);
	rr_txlog_entry_t c = commit_entry(2, 1);

	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_entry(a, &c) == RR_OK);

	rr_meta_t m;
	rr_topic_def_t got;

	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK);
	CHECK(m.applied_index == 2 && m.topic_count == 1);
	CHECK(rr_meta_topic_def(&m.topics[0], &got));
	CHECK(got.topic_id == 1 && got.partition_count == 2 && strcmp(got.name, "orders") == 0);
	CHECK(got.max_message_bytes == 4096 && got.segment_bytes == 65536 && got.encrypted == 0);
	CHECK(m.topics[0].next_seq == 2);

	uint64_t msgs = m.topics[0].next_offsets[0] + m.topics[0].next_offsets[1];

	CHECK(msgs == 1);
	rr_meta_free(&m);
	rr_apply_destroy(a);
	clean();
	return 0;
}

/* A crash before the checkpoint: the entry is applied again and finds the files it made. */
static int test_apply_again_after_crash(void)
{
	rr_apply_t *a;

	CHECK(new_apply(&a, 1) == 0);

	rr_topic_def_t d = make_def(1, 2, "orders");
	rr_txlog_entry_t e = topic_entry(1, &d);
	rr_txlog_entry_t c = commit_entry(2, 1);

	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_entry(a, &c) == RR_OK);
	rr_apply_destroy(a);
	close_all();

	rr_apply_topic_ops_t ops = {.open_topic = fake_open, .ctx = NULL};

	CHECK(rr_apply_create(0, &a) == RR_OK);
	rr_apply_set_topic_ops(a, &ops);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_entry(a, &c) == RR_OK);

	uint64_t seq = 0;

	CHECK(rr_apply_topic_next_seq(a, 1, &seq) == RR_OK && seq == 2);

	/* The segments held the message already, so it was written once. */
	rr_meta_t m;

	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK);
	CHECK(m.topics[0].next_offsets[0] + m.topics[0].next_offsets[1] == 1);
	rr_meta_free(&m);
	rr_apply_destroy(a);
	clean();
	return 0;
}

static int test_failures(void)
{
	rr_apply_t *a;
	rr_topic_def_t d = make_def(1, 1, "orders");
	rr_txlog_entry_t e = topic_entry(1, &d);

	/* No ops: the entry cannot be applied, and the apply stops for good. */
	CHECK(new_apply(&a, 0) == 0);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_UNIMPL);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_IO);
	rr_apply_destroy(a);

	/* The ops fail. */
	CHECK(new_apply(&a, 1) == 0);
	fail_open = 1;
	CHECK(rr_apply_entry(a, &e) == RR_ERR_IO);
	CHECK(rr_apply_applied_index(a) == 0);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_IO);
	rr_apply_destroy(a);

	/* A bad payload is corrupt. */
	CHECK(new_apply(&a, 1) == 0);
	e = topic_entry(1, &d);
	e.payload_len--;
	CHECK(rr_apply_entry(a, &e) == RR_ERR_CORRUPT);
	CHECK(open_calls == 0);
	rr_apply_destroy(a);

	CHECK(new_apply(&a, 1) == 0);
	d.name[0] = '/';
	e = topic_entry(1, &d);
	CHECK(e.payload_len == 0);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_CORRUPT);
	rr_apply_destroy(a);

	clean();
	return 0;
}

static uint8_t detach_buf[RR_DETACH_PAYLOAD_MAX_BYTES];

static rr_txlog_entry_t detach_entry(uint64_t index, const rr_detach_t *d)
{
	size_t len = 0;
	rr_txlog_entry_t e = {0};

	if (rr_detach_encode(d, detach_buf, &len) != RR_OK) {
		len = 0;
	}

	e.index = index;
	e.term = 1;
	e.kind = RR_TXLOG_DETACH;
	e.group_id = GROUP;
	e.payload = detach_buf;
	e.payload_len = (uint32_t) len;
	return e;
}

static uint64_t first_of(const rr_apply_t *a, uint32_t topic_id)
{
	const _Atomic uint64_t *f = rr_apply_topic_first(a, topic_id);

	return f == NULL ? 0 : atomic_load(f);
}

/* DETACH raises the first sequence and calls the detach op for the partitions with a floor. */
static int test_detach(void)
{
	rr_apply_t *a;
	rr_apply_topic_ops_t ops = {.open_topic = fake_open, .detach = fake_detach, .ctx = NULL};
	rr_topic_def_t d = make_def(1, 2, "orders");
	rr_txlog_entry_t e = topic_entry(1, &d);

	CHECK(new_apply(&a, 0) == 0);
	rr_apply_set_topic_ops(a, &ops);
	detach_count = 0;
	fail_detach = 0;
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(first_of(a, 1) == 1 && rr_apply_topic_first(a, 9) == NULL);
	CHECK(rr_apply_topic_count(a) == 1 && rr_apply_topic_id_at(a, 0) == 1);
	CHECK(rr_apply_topic_id_at(a, 1) == 0);

	for (uint64_t i = 2; i <= 5; i++) {
		rr_txlog_entry_t c = commit_entry(i, 1);

		CHECK(rr_apply_entry(a, &c) == RR_OK);
	}

	/* Messages 1 to 4 exist: cut below 3, partition 0 to offset 2, partition 1 nothing. */
	rr_detach_t cut = {.topic_id = 1, .first_seq = 3, .part_count = 2, .floors = {2, 0}};

	e = detach_entry(6, &cut);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_applied_index(a) == 6);
	CHECK(first_of(a, 1) == 3 && detach_count == 1);
	CHECK(detach_calls[0].topic_id == 1 && detach_calls[0].part == 0 && detach_calls[0].floor == 2);

	/* The first sequence never goes down. The floors still reach the op. */
	cut.first_seq = 2;
	cut.floors[1] = 5;
	e = detach_entry(7, &cut);
	CHECK(rr_apply_entry(a, &e) == RR_OK && first_of(a, 1) == 3 && detach_count == 3);
	CHECK(detach_calls[2].part == 1 && detach_calls[2].floor == 5);

	/* Entries that cannot apply are no-ops, the same on every node. */
	cut = (rr_detach_t) {.topic_id = 9, .first_seq = 4, .part_count = 2};
	e = detach_entry(8, &cut);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_applied_index(a) == 8);
	cut = (rr_detach_t) {.topic_id = 1, .first_seq = 4, .part_count = 3, .floors = {9, 9, 9}};
	e = detach_entry(9, &cut);
	CHECK(rr_apply_entry(a, &e) == RR_OK && first_of(a, 1) == 3);
	cut = (rr_detach_t) {.topic_id = 1, .first_seq = 6, .part_count = 2, .floors = {9, 9}};
	e = detach_entry(10, &cut);
	CHECK(rr_apply_entry(a, &e) == RR_OK && first_of(a, 1) == 3 && detach_count == 3);

	/* A failed delete is logged and the apply goes on. */
	fail_detach = 1;
	cut = (rr_detach_t) {.topic_id = 1, .first_seq = 4, .part_count = 2, .floors = {3, 3}};
	e = detach_entry(11, &cut);
	CHECK(rr_apply_entry(a, &e) == RR_OK && first_of(a, 1) == 4 && detach_count == 5);
	fail_detach = 0;

	/* A bad payload is corrupt and stops the apply. */
	e = detach_entry(12, &cut);
	e.payload_len--;
	CHECK(rr_apply_entry(a, &e) == RR_ERR_CORRUPT);

	/* The checkpoint holds the first sequence and the retention, and a restart gets them back. */
	rr_apply_destroy(a);
	CHECK(new_apply(&a, 0) == 0);
	rr_apply_set_topic_ops(a, &ops);
	d.retention_ms = 5000;
	e = topic_entry(1, &d);
	CHECK(rr_apply_entry(a, &e) == RR_OK);

	for (uint64_t i = 2; i <= 3; i++) {
		rr_txlog_entry_t c = commit_entry(i, 1);

		CHECK(rr_apply_entry(a, &c) == RR_OK);
	}

	cut = (rr_detach_t) {.topic_id = 1, .first_seq = 2, .part_count = 2, .floors = {0, 0}};
	e = detach_entry(4, &cut);
	CHECK(rr_apply_entry(a, &e) == RR_OK);

	rr_meta_t m;
	rr_topic_def_t got;

	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK);
	CHECK(m.topics[0].first_seq == 2 && m.topics[0].retention_ms == 5000);
	CHECK(rr_meta_topic_def(&m.topics[0], &got) && got.retention_ms == 5000);

	rr_apply_t *b;
	rr_segment_t *segs[2] = {open_segs[0], open_segs[1]};
	rr_apply_topic_t t = {.topic_id = 1,
	                      .partition_count = 2,
	                      .segments = segs,
	                      .next_seq = m.topics[0].next_seq,
	                      .next_offsets = m.topics[0].next_offsets,
	                      .def = &got,
	                      .first_seq = m.topics[0].first_seq};

	CHECK(rr_apply_create(4, &b) == RR_OK);
	CHECK(rr_apply_add_topic(b, &t) == RR_OK && first_of(b, 1) == 2);
	rr_apply_destroy(b);
	rr_meta_free(&m);
	rr_apply_destroy(a);
	clean();
	return 0;
}

static int new_rolling_apply(rr_apply_t **a, rr_topic_def_t *d)
{
	rr_apply_topic_ops_t ops = {.open_topic = fake_open, .roll = fake_roll, .ctx = NULL};

	CHECK(new_apply(a, 0) == 0);
	rr_apply_set_topic_ops(*a, &ops);
	roll_calls = 0;
	fail_roll = 0;
	*d = make_def(1, 1, "orders");
	d->segment_bytes = 1;
	return 0;
}

/* A full segment is replaced before the next batch. An empty one never rolls. */
static int test_roll(void)
{
	rr_apply_t *a;
	rr_topic_def_t d;

	CHECK(new_rolling_apply(&a, &d) == 0);

	rr_txlog_entry_t e = topic_entry(1, &d);

	CHECK(rr_apply_entry(a, &e) == RR_OK);

	for (uint64_t i = 2; i <= 6; i++) {
		rr_txlog_entry_t c = commit_entry(i, 1);

		CHECK(rr_apply_entry(a, &c) == RR_OK);
		CHECK(roll_calls == (int) (i - 2));
	}

	uint64_t seq = 0;

	CHECK(rr_apply_topic_next_seq(a, 1, &seq) == RR_OK && seq == 6);
	CHECK(open_count == 1);
	CHECK(rr_segment_base_offset(open_segs[0]) == 4 && rr_segment_next_offset(open_segs[0]) == 5);

	rr_meta_t m;

	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK && m.topics[0].next_offsets[0] == 5);
	rr_meta_free(&m);

	/* Applied again over the same files: every message is skipped and nothing rolls. */
	rr_apply_t *b;
	rr_segment_t *last = open_segs[0];
	rr_apply_topic_t t = {
	    .topic_id = 1, .partition_count = 1, .segments = &last, .next_seq = 1, .def = &d};

	CHECK(rr_apply_create(1, &b) == RR_OK);

	rr_apply_topic_ops_t ops = {.open_topic = fake_open, .roll = fake_roll, .ctx = NULL};

	rr_apply_set_topic_ops(b, &ops);
	CHECK(rr_apply_add_topic(b, &t) == RR_OK);

	for (uint64_t i = 2; i <= 6; i++) {
		rr_txlog_entry_t c = commit_entry(i, 1);

		CHECK(rr_apply_entry(b, &c) == RR_OK);
	}

	CHECK(roll_calls == 4);
	CHECK(rr_apply_topic_next_seq(b, 1, &seq) == RR_OK && seq == 6);
	CHECK(rr_segment_next_offset(last) == 5);

	rr_apply_destroy(b);
	rr_apply_destroy(a);
	clean();
	return 0;
}

static int test_roll_failure(void)
{
	rr_apply_t *a;
	rr_topic_def_t d;

	CHECK(new_rolling_apply(&a, &d) == 0);

	rr_txlog_entry_t e = topic_entry(1, &d);
	rr_txlog_entry_t c = commit_entry(2, 1);

	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_entry(a, &c) == RR_OK);
	fail_roll = 1;
	c = commit_entry(3, 1);
	CHECK(rr_apply_entry(a, &c) == RR_ERR_IO && rr_apply_applied_index(a) == 2);
	CHECK(rr_apply_entry(a, &c) == RR_ERR_IO);
	CHECK(rr_segment_next_offset(open_segs[0]) == 1);
	rr_apply_destroy(a);
	clean();
	return 0;
}

int main(void)
{
	if (test_create_and_commit() != 0 || test_duplicates() != 0 || test_id_mark() != 0 ||
	    test_checkpoint_keeps_config() != 0 || test_apply_again_after_crash() != 0 ||
	    test_failures() != 0 || test_roll() != 0 || test_roll_failure() != 0 ||
	    test_detach() != 0) {
		clean();
		return 1;
	}

	clean();
	return 0;
}
