/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/abi/ext.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/alter_payload.h"
#include "ratchet/format/config_payload.h"
#include "ratchet/format/detach_payload.h"
#include "ratchet/format/drop_payload.h"
#include "ratchet/format/ext_payload.h"
#include "ratchet/format/extfile_payload.h"
#include "ratchet/format/file_header.h"
#include "ratchet/format/founding_payload.h"
#include "ratchet/format/group_payload.h"
#include "ratchet/format/partition.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/format/txn_payload.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/dl.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/idindex.h"
#include "ratchet/storage/metafile.h"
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
static rr_status_t fake_open(void *ctx, const rr_topic_def_t *def, const uint64_t *synced_next,
                             rr_segment_t **segments)
{
	(void) ctx;
	RR_UNUSED(synced_next);
	open_calls++;

	if (fail_open) {
		return RR_ERR_IO;
	}

	for (uint32_t p = 0; p < def->partition_count; p++) {
		char path[128];
		rr_segment_t *seg = NULL;

		snprintf(path, sizeof(path), "%s/t%u-p%u.prt", DIR_NAME, (unsigned) def->topic_id,
		         (unsigned) p);

		rr_status_t st = rr_segment_open(path, 0, NULL, 0, &seg);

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
static int fail_roll;                /* 1: roll returns RR_ERR_IO */
static uint32_t roll_ext_version[8]; /* the extension version of the def each roll was given */
static uint32_t roll_ext_count[8];   /* its extension count */

/* The server's contract: sync the old writer, make the next file, take over the old writer. */
static rr_status_t fake_roll(void *ctx, const rr_topic_def_t *def, uint32_t part, rr_segment_t *old,
                             rr_segment_t **fresh)
{
	(void) ctx;

	if (roll_calls < 8) {
		roll_ext_version[roll_calls] = def->ext_version;
		roll_ext_count[roll_calls] = def->ext_count;
	}

	roll_calls++;

	if (fail_roll || rr_segment_sync(old) != RR_OK) {
		return RR_ERR_IO;
	}

	char path[128];
	rr_segment_t *seg = NULL;
	rr_segment_config_t cfg = {0};
	uint64_t base = rr_segment_next_offset(old);

	snprintf(path, sizeof(path), "%s/t%u-p%u-%llu.prt", DIR_NAME, (unsigned) def->topic_id,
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
static uint64_t detach_index; /* the entry of the last call */
static int fail_detach;       /* 1: detach returns RR_ERR_IO */

static rr_status_t fake_detach(void *ctx, const rr_topic_def_t *def, uint32_t part, uint64_t floor,
                               uint64_t index)
{
	(void) ctx;
	detach_index = index;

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
	d.group_id = RR_GROUP_DEFAULT_ID;
	d.partition_count = parts;
	d.max_message_bytes = 1u << 20;
	d.segment_bytes = 1ull << 30;
	snprintf(d.name, sizeof(d.name), "%s", name);
	return d;
}

static uint8_t pay[RR_TOPIC_CREATE_MAX_BYTES];

static rr_txlog_entry_t topic_entry(uint64_t index, const rr_topic_def_t *d)
{
	size_t len = 0;
	rr_txlog_entry_t e = {0};

	if (rr_topic_create_encode(d, "", pay, &len) != RR_OK) {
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

static rr_txlog_entry_t commit_entry_key(uint64_t index, uint32_t topic_id, uint8_t key)
{
	static const uint8_t value[1] = {9};
	rr_txn_msg_t m;
	size_t len = 0;
	rr_txlog_entry_t e = {0};

	memset(&m, 0, sizeof(m));
	m.topic_id = topic_id;
	memset(m.rec.idem_key, 5, RR_IDEM_KEY_BYTES);
	m.rec.idem_key[0] = key;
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

/* Every entry has its own message id, so no commit is a duplicate of an earlier one. */
static rr_txlog_entry_t commit_entry(uint64_t index, uint32_t topic_id)
{
	return commit_entry_key(index, topic_id, (uint8_t) index);
}

/* One commit with two messages that carry the same id. */
static rr_txlog_entry_t commit_pair(uint64_t index, uint32_t topic_id, uint8_t key)
{
	static const uint8_t value[1] = {9};
	rr_txn_msg_t m[2];
	size_t len = 0;
	rr_txlog_entry_t e = {0};

	memset(m, 0, sizeof(m));

	for (int i = 0; i < 2; i++) {
		m[i].topic_id = topic_id;
		memset(m[i].rec.idem_key, 5, RR_IDEM_KEY_BYTES);
		m[i].rec.idem_key[0] = key;
		m[i].rec.value = value;
		m[i].rec.value_len = 1;
	}

	rr_txn_payload_t p = {1, 1, 1000u * index, m, 2};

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
	CHECK(rr_apply_create(0, segment_buf, a) == RR_OK);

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
	rr_status_t st = RR_OK;

	e = topic_entry(2, &same_id);
	rr_apply_watch(a, 2);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_applied_index(a) == 2);
	CHECK(rr_apply_watch_result(a, &st) && st == RR_ERR_EXISTS);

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

	CHECK(rr_apply_create(0, segment_buf, &a) == RR_OK);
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
/* A message whose id is in the window of its topic is dropped: no sequence, no offset. */
static int test_duplicate_ids(void)
{
	rr_apply_t *a;
	uint32_t dropped = 0;
	bool rejected = false;
	uint64_t seq = 0;
	rr_topic_def_t d = make_def(1, 2, "orders");
	rr_topic_def_t d2 = make_def(2, 1, "other");
	rr_txlog_entry_t e = topic_entry(1, &d);

	CHECK(new_apply(&a, 1) == 0);
	CHECK(rr_apply_entry(a, &e) == RR_OK);

	e = commit_entry_key(2, 1, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_next_seq(a, 1, &seq) == RR_OK && seq == 2);
	CHECK(!rr_apply_take_result(a, 2, &dropped, &rejected));

	/* The same id again: the first message stays and the apply says so. */
	e = commit_entry_key(3, 1, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_next_seq(a, 1, &seq) == RR_OK && seq == 2);
	CHECK(rr_apply_take_result(a, 3, &dropped, &rejected) && dropped == 1 && !rejected);
	CHECK(!rr_apply_take_result(a, 3, &dropped, &rejected));

	e = commit_entry_key(4, 1, 2);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_next_seq(a, 1, &seq) == RR_OK && seq == 3);

	/* The window is per topic. */
	e = topic_entry(5, &d2);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	e = commit_entry_key(6, 2, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_next_seq(a, 2, &seq) == RR_OK && seq == 2);

	/* Two messages with one id in one entry: the first stays. */
	e = commit_pair(7, 1, 3);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_next_seq(a, 1, &seq) == RR_OK && seq == 4);
	CHECK(rr_apply_take_result(a, 7, &dropped, &rejected) && dropped == 1);

	/* A commit that drops every message still advances the applied index. */
	e = commit_entry_key(8, 1, 3);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_applied_index(a) == 8);
	CHECK(rr_apply_topic_next_seq(a, 1, &seq) == RR_OK && seq == 4);
	CHECK(rr_apply_take_result(a, 8, &dropped, &rejected) && dropped == 1);

	rr_apply_destroy(a);
	clean();
	return 0;
}

/* The window moves with the first sequence: an id below it can be published again. */
static int test_window_follows_detach(void)
{
	rr_apply_t *a;
	rr_apply_topic_ops_t ops = {.open_topic = fake_open, .detach = fake_detach, .ctx = NULL};
	rr_topic_def_t d = make_def(1, 2, "orders");
	rr_txlog_entry_t e = topic_entry(1, &d);
	uint32_t dropped = 0;
	bool rejected = false;
	uint64_t seq = 0;

	CHECK(new_apply(&a, 0) == 0);
	rr_apply_set_topic_ops(a, &ops);
	detach_count = 0;
	fail_detach = 0;
	CHECK(rr_apply_entry(a, &e) == RR_OK);

	/* Keys 2 to 5 are sequences 1 to 4. */
	for (uint64_t i = 2; i <= 5; i++) {
		e = commit_entry(i, 1);
		CHECK(rr_apply_entry(a, &e) == RR_OK);
	}

	rr_detach_t cut = {.topic_id = 1, .first_seq = 3, .part_count = 2, .floors = {0, 0}};

	e = detach_entry(6, &cut);
	CHECK(rr_apply_entry(a, &e) == RR_OK);

	e = commit_entry_key(7, 1, 2);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(!rr_apply_take_result(a, 7, &dropped, &rejected));
	CHECK(rr_apply_topic_next_seq(a, 1, &seq) == RR_OK && seq == 6);

	e = commit_entry_key(8, 1, 4);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_take_result(a, 8, &dropped, &rejected) && dropped == 1);
	CHECK(rr_apply_topic_next_seq(a, 1, &seq) == RR_OK && seq == 6);

	rr_apply_destroy(a);
	clean();
	return 0;
}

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

	CHECK(rr_apply_create(4, segment_buf, &b) == RR_OK);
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

	CHECK(rr_apply_create(1, segment_buf, &b) == RR_OK);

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

static unsigned index_calls;
static size_t index_ids;   /* ids written over all calls */
static int index_mixed;    /* 1: an index got an id of another partition */
static int fail_index;     /* 1: writing an index returns RR_ERR_IO */
static uint64_t index_top; /* the highest sequence written */
static size_t index_last;  /* ids written by the last call */

static rr_status_t write_index(const rr_topic_def_t *def, uint32_t part, uint64_t base_offset,
                               rr_idindex_entry_t *entries, size_t n, rr_idindex_t **out)
{
	char path[128];
	rr_idindex_config_t cfg = {0};

	if (fail_index) {
		return RR_ERR_IO;
	}

	for (size_t i = 0; i < n; i++) {
		index_mixed |= rr_partition_for(entries[i].id, def->partition_count) != part;
		index_top = entries[i].seq > index_top ? entries[i].seq : index_top;
	}

	index_calls++;
	index_ids += n;
	index_last = n;
	snprintf(path, sizeof(path), "%s/t%u-p%u-%llu.idx", DIR_NAME, (unsigned) def->topic_id,
	         (unsigned) part, (unsigned long long) base_offset);
	cfg.path = path;
	cfg.group_id = GROUP;
	cfg.topic_id = def->topic_id;
	cfg.partition = part;
	cfg.base_offset = base_offset;

	rr_status_t st = rr_idindex_write(&cfg, entries, n);

	return st == RR_OK ? rr_idindex_open(path, NULL, out) : st;
}

#define JOBS_MAX 8u

/* A start_seal job that the test runs by hand, as the server's index thread does. */
typedef struct fake_job {
	rr_topic_def_t def;
	uint32_t part;
	rr_segment_t *old;
	uint64_t base;
	uint64_t below;
	rr_idset_t *ids;
} fake_job_t;

static fake_job_t jobs[JOBS_MAX];
static size_t job_count;
static size_t jobs_ended;
static int fail_start;   /* 1: start_seal returns RR_ERR_NOMEM */
static int bad_base;     /* 1: a job got a handle of another base offset */
static size_t no_handle; /* jobs that got no handle: their file waited */

static rr_status_t fake_start_seal(void *ctx, const rr_topic_def_t *def, uint32_t part,
                                   rr_segment_t *old, uint64_t base, uint64_t below,
                                   rr_idset_t *ids)
{
	RR_UNUSED(ctx);

	if (fail_start || job_count == JOBS_MAX) {
		rr_segment_close(old);
		return RR_ERR_NOMEM;
	}

	bad_base |= old != NULL && rr_segment_base_offset(old) != base;
	no_handle += old == NULL ? 1u : 0u;
	jobs[job_count++] = (fake_job_t) {*def, part, old, base, below, ids};
	return RR_OK;
}

static void end_job(size_t i)
{
	rr_segment_close(jobs[i].old);
	rr_idset_destroy(jobs[i].ids);
	jobs[i] = jobs[--job_count];
	jobs_ended++;
}

/*
 * Run the job i: write the index of the ids below the cut and hand back the rest. A job that fails
 * stays queued. Returns the answer of rr_apply_seal_done, or the failure.
 */
static rr_status_t run_job(rr_apply_t *a, size_t i)
{
	fake_job_t *j = &jobs[i];
	rr_idindex_entry_t *list = NULL;
	rr_idindex_t *ix = NULL;
	size_t n = 0;
	size_t rest = 0;
	rr_status_t st = rr_idset_split(j->ids, j->below, &list, &n, &rest);

	if (st == RR_OK && n > 0) {
		st = write_index(&j->def, j->part, j->base, list, n, &ix);
	}

	if (st == RR_OK) {
		st = rr_apply_seal_done(a, j->def.topic_id, j->part, j->ids, ix, list + n, rest);

		if (st != RR_OK) {
			rr_idindex_close(ix);
		}

		if (st == RR_OK || st == RR_ERR_NOT_FOUND) {
			end_job(i);
		}
	}

	rr_free(list);
	return st;
}

/*
 * Run every queued job, and the jobs that the ends start. Each failure stays queued. Returns the
 * number of jobs that ended.
 */
static size_t run_jobs(rr_apply_t *a)
{
	size_t start = jobs_ended;

	for (size_t i = 0; i < job_count;) {
		size_t before = jobs_ended;

		run_job(a, i);

		if (jobs_ended == before) {
			i++;
		}
	}

	return jobs_ended - start;
}

static void drop_jobs(void)
{
	while (job_count > 0) {
		end_job(0);
	}
}

/* The partition of the message that commit_entry_key makes for key. */
static uint32_t key_part(uint8_t key, uint32_t parts)
{
	uint8_t id[RR_IDEM_KEY_BYTES];

	memset(id, 5, sizeof(id));
	id[0] = key;
	return rr_partition_for(id, parts);
}

/* Every key from first to last at log index from on is dropped as a repeat. */
static int all_repeats(rr_apply_t *a, uint64_t *index, uint8_t first, uint8_t last)
{
	uint32_t dropped = 0;
	bool rejected = false;

	for (unsigned k = first; k <= last; k++) {
		rr_txlog_entry_t e = commit_entry_key(*index, 1, (uint8_t) k);

		CHECK(rr_apply_entry(a, &e) == RR_OK);
		CHECK(rr_apply_take_result(a, *index, &dropped, &rejected) && dropped == 1);
		(*index)++;
	}

	return 0;
}

/*
 * A roll hands the ids of the sealed file of one partition to a job, which indexes them. The
 * message that starts the new file goes back to memory, and every id stays taken throughout.
 */
static int test_ids_per_partition(void)
{
	rr_apply_t *a;
	rr_apply_topic_ops_t ops = {
	    .open_topic = fake_open, .roll = fake_roll, .start_seal = fake_start_seal};
	rr_topic_def_t d = make_def(1, 2, "orders");
	uint64_t index = 2;
	uint64_t seq = 0;
	uint32_t used[2] = {0};

	CHECK(new_apply(&a, 0) == 0);
	rr_apply_set_topic_ops(a, &ops);
	roll_calls = 0;
	fail_roll = 0;
	index_calls = 0;
	index_ids = 0;
	index_mixed = 0;
	index_top = 0;
	fail_index = 0;
	fail_start = 0;
	no_handle = 0;
	bad_base = 0;
	d.segment_bytes = 1;

	rr_txlog_entry_t e = topic_entry(1, &d);

	CHECK(rr_apply_entry(a, &e) == RR_OK);

	/* Keys 2 to 13: every message after the first of its partition rolls a file of one message. */
	for (unsigned k = 2; k <= 13; k++) {
		used[key_part((uint8_t) k, 2)] = 1;
		e = commit_entry_key(index++, 1, (uint8_t) k);
		CHECK(rr_apply_entry(a, &e) == RR_OK);
		CHECK(all_repeats(a, &index, 2, (uint8_t) k) == 0);
		run_jobs(a);
		CHECK(job_count == 0 && index_calls == (unsigned) roll_calls);
	}

	CHECK(used[0] && used[1] && job_count == 0);
	CHECK(roll_calls == 10 && index_calls == 10 && index_ids == 10 && !index_mixed);
	CHECK(rr_apply_topic_next_seq(a, 1, &seq) == RR_OK && seq == 13);
	CHECK(all_repeats(a, &index, 2, 13) == 0);

	/* A failed job keeps its ids taken. Its partition still rolls; the new files wait behind it. */
	fail_index = 1;

	for (unsigned k = 14; k <= 17; k++, index++) {
		e = commit_entry_key(index, 1, (uint8_t) k);
		CHECK(rr_apply_entry(a, &e) == RR_OK);
		CHECK(run_jobs(a) == 0);
	}

	CHECK(roll_calls == 14 && index_calls == 10 && job_count == 2);
	CHECK(all_repeats(a, &index, 2, 17) == 0);
	fail_index = 0;
	CHECK(run_jobs(a) == 4 && job_count == 0 && index_calls == 14 && no_handle == 2);
	CHECK(all_repeats(a, &index, 2, 17) == 0);

	for (unsigned k = 18; k <= 21; k++, index++) {
		e = commit_entry_key(index, 1, (uint8_t) k);
		CHECK(rr_apply_entry(a, &e) == RR_OK);
		run_jobs(a);
	}

	CHECK(roll_calls == 18 && index_calls == 18 && job_count == 0 && !index_mixed && !bad_base);
	CHECK(index_ids == 18 && index_top < 20);
	CHECK(all_repeats(a, &index, 2, 21) == 0);
	CHECK(rr_apply_topic_next_seq(a, 1, &seq) == RR_OK && seq == 21);

	rr_apply_destroy(a);
	clean();
	return 0;
}

/* A partition holds no id memory until its first message. */
static int test_idle_partitions_cost_nothing(void)
{
	rr_apply_t *a;
	rr_mem_stats_t before;
	rr_mem_stats_t now;
	rr_topic_def_t one = make_def(1, 1, "one");
	rr_topic_def_t many = make_def(2, 8, "many");
	rr_txlog_entry_t e = topic_entry(1, &one);

	CHECK(new_apply(&a, 1) == 0);
	rr_mem_get_stats(RR_MEM_INDEX, &before);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	e = topic_entry(2, &many);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	rr_mem_get_stats(RR_MEM_INDEX, &now);
	CHECK(now.used_bytes == before.used_bytes);

	/* The first message of each topic costs the same, whatever the partition count. */
	e = commit_entry(3, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	rr_mem_get_stats(RR_MEM_INDEX, &now);

	uint64_t first = now.used_bytes - before.used_bytes;

	e = commit_entry(4, 2);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	rr_mem_get_stats(RR_MEM_INDEX, &now);
	CHECK(first > 0 && now.used_bytes - before.used_bytes == 2 * first);

	rr_apply_destroy(a);
	clean();
	return 0;
}

/* A checkpoint records the length of each open segment file, and keeps it when the file grows. */
static int test_checkpoint_active_bytes(void)
{
	rr_apply_t *a;

	CHECK(new_apply(&a, 1) == 0);

	rr_topic_def_t d = make_def(1, 1, "orders");
	rr_txlog_entry_t e = topic_entry(1, &d);
	rr_txlog_entry_t c = commit_entry(2, 1);
	rr_meta_t m;

	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_entry(a, &c) == RR_OK);
	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK);

	uint64_t first = m.topics[0].active_bytes[0];

	CHECK(first >= RR_FILE_HEADER_BYTES && first == rr_segment_size_bytes(open_segs[0]));

	rr_txlog_entry_t c2 = commit_entry(3, 1);

	CHECK(rr_apply_entry(a, &c2) == RR_OK);
	CHECK(rr_segment_size_bytes(open_segs[0]) > first);
	CHECK(m.topics[0].active_bytes[0] == first);
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK);
	CHECK(m.topics[0].active_bytes[0] == rr_segment_size_bytes(open_segs[0]));
	CHECK(m.topics[0].active_bytes[0] > first);

	rr_meta_free(&m);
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

static uint8_t drop_buf[RR_DROP_PAYLOAD_MAX_BYTES];

static rr_txlog_entry_t drop_entry(uint64_t index, uint32_t topic_id, const char *name)
{
	size_t len = 0;
	rr_drop_t d = {.topic_id = topic_id};
	rr_txlog_entry_t e = {0};

	snprintf(d.name, sizeof(d.name), "%s", name);

	if (rr_drop_encode(&d, drop_buf, &len) != RR_OK) {
		len = 0;
	}

	e.index = index;
	e.term = 1;
	e.kind = RR_TXLOG_TOPIC_DROP;
	e.group_id = GROUP;
	e.payload = drop_buf;
	e.payload_len = (uint32_t) len;
	return e;
}

static unsigned drop_count;
static uint32_t dropped_id;
static int fail_drop; /* 1: drop returns RR_ERR_IO */
static uint64_t drop_index;

static rr_status_t fake_drop(void *ctx, const rr_topic_def_t *def, uint64_t index)
{
	(void) ctx;
	drop_index = index;
	drop_count++;
	dropped_id = def->topic_id;
	return fail_drop ? RR_ERR_IO : RR_OK;
}

static unsigned drop_files_count;
static uint64_t drop_files_index;

static rr_status_t fake_drop_files(void *ctx, const rr_topic_def_t *def, uint64_t index)
{
	RR_UNUSED(ctx);
	RR_UNUSED(def);
	drop_files_count++;
	drop_files_index = index;
	return RR_OK;
}

/* One commit with a message for each of two topics. */
static rr_txlog_entry_t commit_two(uint64_t index, uint32_t topic_a, uint32_t topic_b)
{
	static const uint8_t value[1] = {9};
	rr_txn_msg_t m[2];
	size_t len = 0;
	rr_txlog_entry_t e = {0};

	memset(m, 0, sizeof(m));
	m[0].topic_id = topic_a;
	m[1].topic_id = topic_b;

	for (uint8_t i = 0; i < 2; i++) {
		memset(m[i].rec.idem_key, 6 + i, RR_IDEM_KEY_BYTES);
		m[i].rec.idem_key[1] = (uint8_t) index;
		m[i].rec.value = value;
		m[i].rec.value_len = 1;
	}

	rr_txn_payload_t p = {1, 1, 1000u * index, m, 2};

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

static int seed_tables(rr_apply_t *a)
{
	rr_cursor_t cursors[3] = {{.topic_id = 1, .generation = 1, .value = 1, .name = "a"},
	                          {.topic_id = 1, .generation = 1, .value = 1, .name = "b"},
	                          {.topic_id = 2, .generation = 1, .value = 1, .name = "a"}};
	rr_lease_t leases[2] = {{.topic_id = 1, .owner_node = 1, .owner_session = 1, .name = "a"},
	                        {.topic_id = 2, .owner_node = 1, .owner_session = 2, .name = "a"}};
	rr_acl_rule_t rules[4] = {{"spiffe://x/a", "orders", RR_ACL_PUBLISH},
	                          {"spiffe://x/b", "orders", RR_ACL_CONSUME},
	                          {"spiffe://x/a", "ord*", RR_ACL_PUBLISH},
	                          {"spiffe://x/a", "payments", RR_ACL_PUBLISH}};

	CHECK(rr_apply_cursor_load(a, cursors, 3) == RR_OK);
	CHECK(rr_apply_lease_load(a, leases, 2) == RR_OK);
	CHECK(rr_apply_acl_load(a, 5, rules, 4) == RR_OK);
	return 0;
}

/* A drop removes the topic and its rows in one step, and its id is never used again. */
static int test_drop(void)
{
	rr_apply_t *a;
	rr_apply_topic_ops_t ops = {
	    .open_topic = fake_open, .drop = fake_drop, .drop_files = fake_drop_files, .ctx = NULL};
	rr_topic_def_t d1 = make_def(1, 2, "orders");
	rr_topic_def_t d2 = make_def(2, 1, "payments");
	rr_txlog_entry_t e = topic_entry(1, &d1);
	uint64_t index = 1;

	CHECK(new_apply(&a, 0) == 0);
	rr_apply_set_topic_ops(a, &ops);
	drop_count = 0;
	drop_files_count = 0;
	fail_drop = 0;
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	e = topic_entry(++index, &d2);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	e = commit_entry(++index, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(seed_tables(a) == 0);

	/* The counts that a dry run reports. */
	CHECK(rr_cursor_table_count_topic(rr_apply_cursors(a), 1) == 2);
	CHECK(rr_cursor_table_count_topic(rr_apply_cursors(a), 2) == 1);
	CHECK(rr_lease_table_count_topic(rr_apply_leases(a), 1) == 1);
	CHECK(rr_acl_table_count_topic(rr_apply_acl(a), "orders") == 2);
	CHECK(rr_acl_table_count_topic(rr_apply_acl(a), "ord") == 0);

	/* The same meta object is saved again after the drop, as the server does. */
	rr_meta_t m;

	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK && m.topic_count == 2);

	/* The wrong name and an unknown id change nothing. */
	e = drop_entry(++index, 1, "payments");
	CHECK(rr_apply_entry(a, &e) == RR_OK && drop_count == 0 && rr_apply_topic_count(a) == 2);
	e = drop_entry(++index, 9, "orders");
	rr_apply_watch(a, index);
	CHECK(rr_apply_entry(a, &e) == RR_OK && drop_count == 0 && rr_apply_topic_count(a) == 2);

	rr_status_t st = RR_OK;

	CHECK(rr_apply_watch_result(a, &st) && st == RR_ERR_NOT_FOUND);

	uint64_t version = rr_acl_table_version(rr_apply_acl(a));
	uint64_t epoch = rr_apply_lease_epoch(a);

	rr_topic_marks_t *marks = rr_apply_topic_marks(a, 1);
	uint64_t visible = atomic_load(&marks->visible);

	rr_topic_marks_retain(marks);
	e = drop_entry(++index, 1, "orders");
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_applied_index(a) == index);
	CHECK(drop_count == 1 && dropped_id == 1 && drop_index == index);

	/* No writers: the files go in the same entry. */
	CHECK(drop_files_count == 1 && drop_files_index == index);

	/* A reader that holds the marks can still load them. */
	CHECK(atomic_load(&marks->visible) == visible && atomic_load(&marks->first) == 1);
	rr_topic_marks_release(marks);
	CHECK(rr_apply_topic_count(a) == 1 && rr_apply_topic_id_at(a, 0) == 2);
	CHECK(rr_apply_topic_first(a, 1) == NULL && rr_apply_topic_visible(a, 1) == NULL);

	const rr_cursor_table_t *ct = rr_apply_cursors(a);

	CHECK(rr_cursor_table_count(ct) == 1 && rr_cursor_table_find(ct, 2, "a") != NULL);

	const rr_lease_table_t *lt = rr_apply_leases(a);

	CHECK(rr_lease_table_count(lt) == 1 && rr_lease_table_find(lt, 2, "a") != NULL);
	CHECK(rr_apply_lease_epoch(a) == epoch + 1);

	const rr_acl_table_t *at = rr_apply_acl(a);

	CHECK(rr_acl_table_count(at) == 2 && rr_acl_table_version(at) == version + 1);
	CHECK(rr_acl_table_allows(at, "spiffe://x/a", "payments", RR_ACL_PUBLISH));
	CHECK(rr_acl_table_allows(at, "spiffe://x/a", "orders", RR_ACL_PUBLISH));
	CHECK(!rr_acl_table_allows(at, "spiffe://x/b", "orders", RR_ACL_CONSUME));

	/* A second drop of the same id is a no-op. */
	e = drop_entry(++index, 1, "orders");
	CHECK(rr_apply_entry(a, &e) == RR_OK && drop_count == 1);

	/* The id is gone for good. A new topic with the old name gets a new id. */
	CHECK(rr_apply_topic_id_hwm(a) == 2 && rr_apply_next_topic_id(a) == 3);

	rr_topic_def_t again = make_def(1, 1, "orders");

	e = topic_entry(++index, &again);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_topic_count(a) == 1);

	rr_topic_def_t fresh = make_def(3, 1, "orders");
	uint32_t id = 0;

	e = topic_entry(++index, &fresh);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_topic_count(a) == 2);
	CHECK(rr_apply_find_topic_name(a, "orders", &id) == RR_OK && id == 3);

	/* The checkpoint holds the topics that are left and the mark. */
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK && m.topic_count == 2 && m.topic_id_hwm == 3);
	CHECK(m.topics[0].topic_id == 2 && m.topics[1].topic_id == 3);
	CHECK(m.cursor_count == 1 && m.lease_count == 1 && m.acl_count == 2);
	rr_meta_free(&m);

	rr_apply_destroy(a);
	clean();
	return 0;
}

/* A commit or prepare that is in the log after the drop and names the topic must not stop the
 * apply. */
static int test_drop_then_commit(void)
{
	rr_apply_t *a;
	rr_apply_topic_ops_t ops = {.open_topic = fake_open, .drop = fake_drop, .ctx = NULL};
	rr_topic_def_t d1 = make_def(1, 1, "orders");
	rr_topic_def_t d2 = make_def(2, 1, "payments");
	rr_txlog_entry_t e = topic_entry(1, &d1);
	uint64_t seq = 0;

	CHECK(new_apply(&a, 0) == 0);
	rr_apply_set_topic_ops(a, &ops);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	e = topic_entry(2, &d2);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	e = drop_entry(3, 1, "orders");
	CHECK(rr_apply_entry(a, &e) == RR_OK);

	e = commit_entry(4, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_applied_index(a) == 4);

	/* A commit with one message for each topic writes nothing, not even for the live topic. */
	e = commit_two(5, 2, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_applied_index(a) == 5);
	CHECK(rr_apply_topic_next_seq(a, 2, &seq) == RR_OK && seq == 1);

	e = commit_two(6, 1, 2);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_topic_next_seq(a, 2, &seq) == RR_OK &&
	      seq == 1);

	/* An id that never existed is still corrupt and stops the apply. */
	e = commit_entry(7, 9);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_CORRUPT);
	e = commit_entry(8, 2);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_IO);

	rr_apply_destroy(a);
	clean();
	return 0;
}

/* A failed delete of the files is logged and the topic is gone from the apply state. */
static int test_drop_delete_fails(void)
{
	rr_apply_t *a;
	rr_apply_topic_ops_t ops = {.open_topic = fake_open, .drop = fake_drop, .ctx = NULL};
	rr_topic_def_t d1 = make_def(1, 1, "orders");
	rr_txlog_entry_t e = topic_entry(1, &d1);

	CHECK(new_apply(&a, 0) == 0);
	rr_apply_set_topic_ops(a, &ops);
	drop_count = 0;
	fail_drop = 1;
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	e = drop_entry(2, 1, "orders");
	CHECK(rr_apply_entry(a, &e) == RR_OK && drop_count == 1 && rr_apply_topic_count(a) == 0);
	fail_drop = 0;

	rr_apply_destroy(a);
	clean();
	return 0;
}

static uint8_t alter_buf[RR_ALTER_PAYLOAD_MAX_BYTES];

static rr_txlog_entry_t alter_entry(uint64_t index, const rr_alter_t *alter)
{
	size_t len = 0;
	rr_txlog_entry_t e = {0};

	if (rr_alter_encode(alter, alter_buf, &len) != RR_OK) {
		len = 0;
	}

	e.index = index;
	e.term = 1;
	e.kind = RR_TXLOG_TOPIC_ALTER;
	e.group_id = GROUP;
	e.payload = alter_buf;
	e.payload_len = (uint32_t) len;
	return e;
}

static rr_alter_t make_alter(uint32_t id, const char *name, uint32_t version, uint32_t mask)
{
	rr_alter_t al;

	memset(&al, 0, sizeof(al));
	al.topic_id = id;
	al.expected_version = version;
	al.mask = mask;

	if ((mask & RR_ALTER_RETENTION) != 0) {
		al.retention_ms = 60000;
	}

	if ((mask & RR_ALTER_MAX_MESSAGE) != 0) {
		al.max_message_bytes = 2048;
	}

	if ((mask & RR_ALTER_SEGMENT) != 0) {
		al.segment_bytes = 1ull << 20;
	}

	snprintf(al.name, sizeof(al.name), "%s", name);
	return al;
}

static int test_alter(void)
{
	rr_apply_t *a;
	rr_topic_def_t def;

	CHECK(new_apply(&a, 1) == 0);

	rr_topic_def_t d = make_def(1, 2, "orders");
	rr_txlog_entry_t e = topic_entry(1, &d);

	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.settings_version == 1);

	/* One field changes, the others stay, the version goes up once. */
	rr_alter_t al = make_alter(1, "orders", 1, RR_ALTER_RETENTION);

	e = alter_entry(2, &al);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.settings_version == 2);
	CHECK(def.retention_ms == 60000 && def.max_message_bytes == (1u << 20));
	CHECK(def.segment_bytes == (1ull << 30) && def.partition_count == 2 && def.encrypted == 0);

	/* A stale version, a wrong name and an unknown id change nothing. */
	rr_status_t st = RR_OK;

	al.retention_ms = 1;
	e = alter_entry(3, &al);
	rr_apply_watch(a, 3);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_applied_index(a) == 3);
	CHECK(rr_apply_watch_result(a, &st) && st == RR_ERR_CONFLICT);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.settings_version == 2);
	CHECK(def.retention_ms == 60000);

	al = make_alter(1, "other", 2, RR_ALTER_RETENTION);
	al.retention_ms = 99999;
	e = alter_entry(4, &al);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.settings_version == 2);
	CHECK(def.retention_ms == 60000);

	al = make_alter(9, "orders", 2, RR_ALTER_RETENTION);
	al.retention_ms = 99999;
	e = alter_entry(5, &al);
	rr_apply_watch(a, 5);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_applied_index(a) == 5);
	CHECK(rr_apply_watch_result(a, &st) && st == RR_ERR_NOT_FOUND);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.retention_ms == 60000);

	/* The same values again change nothing, so the version stays. */
	al = make_alter(1, "orders", 2, RR_ALTER_RETENTION);
	e = alter_entry(6, &al);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.settings_version == 2);

	/* All three fields in one entry raise the version once. For ever is retention 0. */
	al = make_alter(1, "orders", 2, RR_ALTER_MASK_ALL);
	al.retention_ms = 0;
	e = alter_entry(7, &al);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.settings_version == 3);
	CHECK(def.retention_ms == 0 && def.max_message_bytes == 2048 &&
	      def.segment_bytes == (1u << 20));

	/* The checkpoint keeps the version, and a node that starts from it accepts the next alter. */
	rr_meta_t m;
	rr_topic_def_t saved;

	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK);
	CHECK(m.topics[0].settings_version == 3);
	CHECK(rr_meta_topic_def(&m.topics[0], &saved) && saved.settings_version == 3);
	CHECK(saved.max_message_bytes == 2048 && saved.retention_ms == 0);

	rr_apply_t *b;
	rr_segment_t *segs[2] = {open_segs[0], open_segs[1]};
	rr_apply_topic_t t = {
	    .topic_id = 1, .partition_count = 2, .segments = segs, .next_seq = 1, .def = &saved};

	CHECK(rr_apply_create(7, segment_buf, &b) == RR_OK);
	CHECK(rr_apply_add_topic(b, &t) == RR_OK);
	al = make_alter(1, "orders", 3, RR_ALTER_MAX_MESSAGE);
	al.max_message_bytes = 8192;
	e = alter_entry(8, &al);
	CHECK(rr_apply_entry(b, &e) == RR_OK);
	CHECK(rr_apply_topic_def(b, 1, &def) == RR_OK && def.settings_version == 4);
	CHECK(def.max_message_bytes == 8192);

	al.max_message_bytes = 512;
	e = alter_entry(9, &al);
	CHECK(rr_apply_entry(b, &e) == RR_OK);
	CHECK(rr_apply_topic_def(b, 1, &def) == RR_OK && def.settings_version == 4);

	rr_apply_destroy(b);
	rr_meta_free(&m);
	rr_apply_destroy(a);
	clean();
	return 0;
}

/* A bad payload stops the apply, like any other bad entry. */
static uint8_t attach_buf[RR_TOPIC_ATTACH_MAX_BYTES];

static rr_txlog_entry_t attach_entry(uint64_t index, const rr_topic_def_t *d)
{
	size_t len = 0;
	rr_txlog_entry_t e = {0};

	if (rr_topic_attach_encode(d, attach_buf, &len) != RR_OK) {
		len = 0;
	}

	e.index = index;
	e.term = 1;
	e.kind = RR_TXLOG_TOPIC_ATTACH;
	e.group_id = GROUP;
	e.payload = attach_buf;
	e.payload_len = (uint32_t) len;
	return e;
}

/* The data group follows the topic table: an attach that is repeated or late changes nothing. */
static int test_attach(void)
{
	rr_apply_t *a;
	rr_topic_def_t def;
	uint32_t id = 0;

	CHECK(new_apply(&a, 1) == 0);

	rr_topic_def_t d = make_def(2, 2, "orders");

	d.settings_version = 3;
	d.ext_version = 2;

	rr_txlog_entry_t e = attach_entry(1, &d);

	CHECK(rr_apply_entry(a, &e) == RR_OK && open_calls == 1);
	CHECK(rr_apply_topic_def(a, 2, &def) == RR_OK);
	CHECK(def.settings_version == 3 && def.ext_version == 2);

	uint64_t epoch = rr_apply_topics_epoch(a);

	/* The same version again, and an older one. */
	d.retention_ms = 5;
	e = attach_entry(2, &d);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	d.settings_version = 2;
	e = attach_entry(3, &d);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_topics_epoch(a) == epoch);
	CHECK(rr_apply_topic_def(a, 2, &def) == RR_OK && def.settings_version == 3);
	CHECK(def.retention_ms != 5);

	/* A newer one brings the settings, and nothing else. */
	d.settings_version = 5;
	d.ext_version = 9;
	e = attach_entry(4, &d);
	CHECK(rr_apply_entry(a, &e) == RR_OK && open_calls == 1);
	CHECK(rr_apply_topic_def(a, 2, &def) == RR_OK && def.settings_version == 5);
	CHECK(def.retention_ms == 5 && def.ext_version == 2 && def.partition_count == 2);

	/* A detached topic does not come back, and neither does an id below the mark. */
	e = drop_entry(5, 2, "orders");
	e.kind = RR_TXLOG_TOPIC_DETACH;
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_find_topic_name(a, "orders", &id) == RR_ERR_NOT_FOUND);
	d.settings_version = 6;
	e = attach_entry(6, &d);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	d.topic_id = 1;
	e = attach_entry(7, &d);
	CHECK(rr_apply_entry(a, &e) == RR_OK && open_calls == 1 && rr_apply_topic_count(a) == 0);

	rr_apply_destroy(a);
	clean();
	return 0;
}

/* The apply of the cluster group: definitions with no segments and no ops. */
static int test_definitions_only(void)
{
	rr_apply_topic_ops_t ops = {.definitions_only = true};
	rr_apply_t *a;
	rr_topic_def_t def;
	rr_meta_t m;

	CHECK(rr_apply_create(0, segment_buf, &a) == RR_OK);
	rr_apply_set_topic_ops(a, &ops);

	rr_topic_def_t d = make_def(1, 4, "orders");
	rr_txlog_entry_t e = topic_entry(1, &d);

	CHECK(rr_apply_entry(a, &e) == RR_OK);
	d = make_def(2, 1, "bills");
	e = topic_entry(2, &d);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_topics_epoch(a) == 2);

	rr_alter_t al = make_alter(1, "orders", 1, RR_ALTER_RETENTION);

	e = alter_entry(3, &al);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	e = drop_entry(4, 2, "bills");
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_topics_epoch(a) == 4);

	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK);
	CHECK(m.applied_index == 4 && m.topic_count == 1 && m.topic_id_hwm == 2);
	CHECK(rr_meta_topic_def(&m.topics[0], &def) && def.settings_version == 2);
	CHECK(def.partition_count == 4 && def.retention_ms == 60000);
	rr_meta_free(&m);
	rr_apply_destroy(a);
	return 0;
}

static int test_alter_bad_payload(void)
{
	rr_apply_t *a;

	CHECK(new_apply(&a, 1) == 0);

	rr_topic_def_t d = make_def(1, 1, "orders");
	rr_txlog_entry_t e = topic_entry(1, &d);

	CHECK(rr_apply_entry(a, &e) == RR_OK);

	rr_alter_t al = make_alter(1, "orders", 1, RR_ALTER_RETENTION);

	e = alter_entry(2, &al);
	e.payload_len -= 1;
	CHECK(rr_apply_entry(a, &e) == RR_ERR_CORRUPT);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_IO);
	rr_apply_destroy(a);
	clean();
	return 0;
}

/* The roll reads the segment size of the topic as it is now. */
static int test_alter_segment_bytes(void)
{
	rr_apply_t *a;
	rr_topic_def_t d;

	CHECK(new_rolling_apply(&a, &d) == 0);

	rr_txlog_entry_t e = topic_entry(1, &d);

	CHECK(rr_apply_entry(a, &e) == RR_OK);

	for (uint64_t i = 2; i <= 4; i++) {
		rr_txlog_entry_t c = commit_entry(i, 1);

		CHECK(rr_apply_entry(a, &c) == RR_OK);
	}

	CHECK(roll_calls == 2);

	rr_alter_t al = make_alter(1, "orders", 1, RR_ALTER_SEGMENT);

	e = alter_entry(5, &al);
	CHECK(rr_apply_entry(a, &e) == RR_OK);

	for (uint64_t i = 6; i <= 9; i++) {
		rr_txlog_entry_t c = commit_entry(i, 1);

		CHECK(rr_apply_entry(a, &c) == RR_OK);
	}

	CHECK(roll_calls == 2);
	rr_apply_destroy(a);
	clean();
	return 0;
}

/* A refused alter and a refused create leave the size the roll reads; an attach moves it. */
static int test_attach_segment_bytes(void)
{
	rr_apply_t *a;
	rr_topic_def_t d;
	uint64_t seq = 0;

	CHECK(new_rolling_apply(&a, &d) == 0);

	rr_txlog_entry_t e = topic_entry(1, &d);

	CHECK(rr_apply_entry(a, &e) == RR_OK);

	for (uint64_t i = 2; i <= 4; i++) {
		rr_txlog_entry_t c = commit_entry(i, 1);

		CHECK(rr_apply_entry(a, &c) == RR_OK);
	}

	CHECK(roll_calls == 2);

	rr_alter_t stale = make_alter(1, "orders", 7, RR_ALTER_SEGMENT);
	rr_topic_def_t taken = make_def(2, 1, "orders");

	e = alter_entry(5, &stale);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	e = topic_entry(6, &taken);
	CHECK(rr_apply_entry(a, &e) == RR_OK && !rr_apply_has_topic(a, 2));
	e = commit_entry(7, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK && roll_calls == 3);
	CHECK(rr_apply_topic_next_seq(a, 1, &seq) == RR_OK && seq == 5);

	rr_topic_def_t next = d;

	next.segment_bytes = 64u * 1024u * 1024u;
	next.settings_version = 2;
	next.ext_version = 1;
	e = attach_entry(8, &next);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_def(a, 1, &next) == RR_OK && next.segment_bytes == 64u * 1024u * 1024u);

	for (uint64_t i = 9; i <= 12; i++) {
		rr_txlog_entry_t c = commit_entry(i, 1);

		CHECK(rr_apply_entry(a, &c) == RR_OK);
	}

	CHECK(roll_calls == 3);
	CHECK(rr_apply_topic_next_seq(a, 1, &seq) == RR_OK && seq == 9);
	rr_apply_destroy(a);
	clean();
	return 0;
}

static int blob_writes;
static int blob_removes;
static char blob_last_name[RR_EXT_NAME_BYTES];
static uint8_t blob_last[16];
static size_t blob_last_len;
static int fail_blob_write;

static rr_status_t fake_blob_write(void *ctx, uint32_t topic_id, bool encrypted,
                                   const char *ext_name, const uint8_t *blob, size_t len)
{
	(void) ctx;
	(void) topic_id;
	(void) encrypted;

	if (fail_blob_write) {
		return RR_ERR_IO;
	}

	blob_writes++;
	snprintf(blob_last_name, sizeof(blob_last_name), "%s", ext_name);
	blob_last_len = len < sizeof(blob_last) ? len : sizeof(blob_last);

	if (blob_last_len != 0) {
		memcpy(blob_last, blob, blob_last_len);
	}

	return RR_OK;
}

static rr_status_t fake_blob_remove(void *ctx, uint32_t topic_id, const char *ext_name)
{
	(void) ctx;
	(void) topic_id;
	(void) ext_name;
	blob_removes++;
	return RR_OK;
}

static uint8_t ext_buf[RR_EXT_HEAD_BYTES + RR_TOPIC_NAME_MAX + 1024];

static rr_ext_change_t make_change(uint32_t id, const char *name, uint32_t version)
{
	rr_ext_change_t c;

	memset(&c, 0, sizeof(c));
	c.topic_id = id;
	c.expected_version = version;
	snprintf(c.topic_name, sizeof(c.topic_name), "%s", name);
	return c;
}

static void add_row(rr_ext_change_t *c, const char *name, uint8_t flags, const uint8_t *blob,
                    uint32_t len)
{
	rr_ext_row_t *r = &c->rows[c->count++];

	snprintf(r->ext.name, sizeof(r->ext.name), "%s", name);
	r->ext.flags = flags;
	r->blob = blob;
	r->blob_len = len;
}

static rr_txlog_entry_t ext_entry(uint64_t index, const rr_ext_change_t *c)
{
	size_t len = 0;
	rr_txlog_entry_t e = {0};

	if (rr_ext_change_size(c) > sizeof(ext_buf) ||
	    rr_ext_change_encode(c, ext_buf, &len) != RR_OK) {
		len = 0;
	}

	e.index = index;
	e.term = 1;
	e.kind = RR_TXLOG_TOPIC_EXT;
	e.group_id = GROUP;
	e.payload = ext_buf;
	e.payload_len = (uint32_t) len;
	return e;
}

static int new_ext_apply(rr_apply_t **a)
{
	rr_apply_topic_ops_t ops = {.open_topic = fake_open,
	                            .ext_blob_write = fake_blob_write,
	                            .ext_blob_remove = fake_blob_remove,
	                            .ctx = NULL};

	CHECK(new_apply(a, 1) == 0);
	rr_apply_set_topic_ops(*a, &ops);
	blob_writes = 0;
	blob_removes = 0;
	fail_blob_write = 0;
	return 0;
}

/* The enabled set of a topic: a create with extensions, a change, the guards and the checkpoint. */
static int test_ext(void)
{
	static const uint8_t blob[3] = {1, 2, 3};
	rr_apply_t *a;
	rr_topic_def_t def;

	CHECK(new_ext_apply(&a) == 0);

	/* A create with one extension starts at version 1 with the set in place. */
	rr_topic_def_t d = make_def(1, 1, "orders");

	d.ext_count = 1;
	snprintf(d.exts[0].name, sizeof(d.exts[0].name), "rr_protobuf");
	d.exts[0].flags = RR_TOPIC_EXT_APPLY_HOOKS;

	rr_txlog_entry_t e = topic_entry(1, &d);

	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.ext_version == 1 && def.ext_count == 1);
	CHECK(strcmp(def.exts[0].name, "rr_protobuf") == 0 && def.exts[0].flags == 1);

	/* Add a second extension and keep the first one's blob: one version bump, one blob write. */
	rr_ext_change_t c = make_change(1, "orders", 1);

	add_row(&c, "rr_protobuf", RR_TOPIC_EXT_APPLY_HOOKS | RR_TOPIC_EXT_KEEP_BLOB, NULL, 0);
	add_row(&c, "other", 0, blob, sizeof(blob));
	e = ext_entry(2, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.ext_version == 2 && def.ext_count == 2);
	CHECK(strcmp(def.exts[1].name, "other") == 0 && def.exts[1].flags == 0);
	CHECK(blob_writes == 1 && blob_removes == 0 && strcmp(blob_last_name, "other") == 0);
	CHECK(blob_last_len == 3 && memcmp(blob_last, blob, 3) == 0);

	/* A stale version, a wrong name and an unknown id change nothing. */
	c = make_change(1, "orders", 1);
	e = ext_entry(3, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_applied_index(a) == 3);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.ext_version == 2 && def.ext_count == 2);

	c = make_change(1, "wrong", 2);
	e = ext_entry(4, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.ext_version == 2 && def.ext_count == 2);

	c = make_change(9, "orders", 2);
	e = ext_entry(5, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_applied_index(a) == 5);
	CHECK(blob_writes == 1 && blob_removes == 0);

	/* An older version that comes late is ignored, with its blob. */
	rr_status_t st = RR_OK;

	c = make_change(1, "orders", 1);
	add_row(&c, "other", 0, blob, sizeof(blob));
	e = ext_entry(6, &c);
	rr_apply_watch(a, 6);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_watch_result(a, &st) && st == RR_ERR_CONFLICT);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.ext_version == 2 && def.ext_count == 2);
	CHECK(blob_writes == 1);

	/* The checkpoint keeps the set and the version. */
	rr_meta_t m;
	rr_topic_def_t saved;

	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK);
	CHECK(m.topics[0].ext_version == 2 && m.topics[0].ext_count == 2);
	CHECK(rr_meta_topic_def(&m.topics[0], &saved) && saved.ext_version == 2);
	CHECK(saved.ext_count == 2 && strcmp(saved.exts[1].name, "other") == 0);

	/* Disable one: it leaves the set and its blob is deleted. A bump of one. */
	c = make_change(1, "orders", 2);
	add_row(&c, "rr_protobuf", RR_TOPIC_EXT_APPLY_HOOKS | RR_TOPIC_EXT_KEEP_BLOB, NULL, 0);
	e = ext_entry(7, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.ext_version == 3 && def.ext_count == 1);
	CHECK(blob_removes == 1 && blob_writes == 1);

	/* A new blob for an enabled extension is a change even when the set is the same. */
	c = make_change(1, "orders", 3);
	add_row(&c, "rr_protobuf", RR_TOPIC_EXT_APPLY_HOOKS, blob, sizeof(blob));
	e = ext_entry(8, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.ext_version == 4 && blob_writes == 2);

	/* A failed blob write stops the apply, and the set does not change. */
	fail_blob_write = 1;
	c = make_change(1, "orders", 4);
	add_row(&c, "rr_protobuf", RR_TOPIC_EXT_APPLY_HOOKS, blob, sizeof(blob));
	e = ext_entry(9, &c);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_IO);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.ext_version == 4);

	rr_meta_free(&m);
	rr_apply_destroy(a);
	clean();
	return 0;
}

/* The cluster group takes only the next version. The data group follows and can skip some. */
static int test_ext_follow(void)
{
	static const uint8_t blob[3] = {1, 2, 3};
	rr_apply_t *a;
	rr_topic_def_t def;
	rr_topic_def_t d = make_def(1, 1, "orders");

	CHECK(new_ext_apply(&a) == 0);

	rr_txlog_entry_t e = topic_entry(1, &d);

	CHECK(rr_apply_entry(a, &e) == RR_OK);

	rr_ext_change_t c = make_change(1, "orders", 4);

	add_row(&c, "other", 0, blob, sizeof(blob));
	e = ext_entry(2, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.ext_version == 5 && def.ext_count == 1);
	CHECK(def.exts[0].blob_version == 5 && blob_writes == 1);

	/* The same set still moves the version: changes that cancel out were skipped. */
	c = make_change(1, "orders", 6);
	add_row(&c, "other", RR_TOPIC_EXT_KEEP_BLOB, NULL, 0);
	e = ext_entry(3, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.ext_version == 7);
	CHECK(def.exts[0].blob_version == 5 && blob_writes == 1);
	rr_apply_destroy(a);
	clean();

	rr_apply_topic_ops_t ops = {.definitions_only = true,
	                            .ext_blob_write = fake_blob_write,
	                            .ext_blob_remove = fake_blob_remove};

	blob_writes = 0;
	CHECK(rr_apply_create(0, segment_buf, &a) == RR_OK);
	rr_apply_set_topic_ops(a, &ops);
	e = topic_entry(1, &d);
	CHECK(rr_apply_entry(a, &e) == RR_OK);

	/* A skipped version is a conflict here. */
	c = make_change(1, "orders", 4);
	add_row(&c, "other", 0, blob, sizeof(blob));
	e = ext_entry(2, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.ext_version == 1 && blob_writes == 0);

	uint64_t epoch = rr_apply_topics_epoch(a);

	c = make_change(1, "orders", 1);
	add_row(&c, "other", 0, blob, sizeof(blob));
	e = ext_entry(3, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_topics_epoch(a) == epoch + 1);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.ext_version == 2 && blob_writes == 1);

	/* The same set with every blob kept changes nothing, so the version stays. */
	c = make_change(1, "orders", 2);
	add_row(&c, "other", RR_TOPIC_EXT_KEEP_BLOB, NULL, 0);
	e = ext_entry(4, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_topics_epoch(a) == epoch + 1);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.ext_version == 2);
	rr_apply_destroy(a);
	return 0;
}

#define FAKE_FILES 4

typedef struct fake_file {
	char ext[64];
	char name[65];
	uint32_t version; /* 0 for no file */
	uint8_t data[16];
	size_t len;
} fake_file_t;

static fake_file_t fake_files[FAKE_FILES];
static int file_writes;
static int file_removes;
static int fail_file_write;
static int fail_file_version;

static fake_file_t *fake_find(const char *ext, const char *name, int make)
{
	for (int i = 0; i < FAKE_FILES; i++) {
		fake_file_t *f = &fake_files[i];

		if (strcmp(f->ext, ext) == 0 && strcmp(f->name, name) == 0) {
			return f;
		}
	}

	for (int i = 0; make && i < FAKE_FILES; i++) {
		fake_file_t *f = &fake_files[i];

		if (f->ext[0] == '\0') {
			snprintf(f->ext, sizeof(f->ext), "%s", ext);
			snprintf(f->name, sizeof(f->name), "%s", name);
			return f;
		}
	}

	return NULL;
}

static rr_status_t fake_file_version(void *ctx, const char *ext, const char *name,
                                     uint32_t *version)
{
	RR_UNUSED(ctx);

	fake_file_t *f = fake_find(ext, name, 0);

	*version = f != NULL ? f->version : 0;
	return fail_file_version ? RR_ERR_IO : RR_OK;
}

static rr_status_t fake_file_write(void *ctx, const char *ext, const char *name, uint32_t version,
                                   const uint8_t *data, size_t len)
{
	RR_UNUSED(ctx);

	fake_file_t *f = fake_find(ext, name, 1);

	if (fail_file_write || f == NULL || len > sizeof(f->data)) {
		return RR_ERR_IO;
	}

	f->version = version;
	f->len = len;

	if (len != 0) {
		memcpy(f->data, data, len);
	}

	file_writes++;
	return RR_OK;
}

static rr_status_t fake_file_remove(void *ctx, const char *ext, const char *name)
{
	RR_UNUSED(ctx);

	fake_file_t *f = fake_find(ext, name, 0);

	if (f != NULL) {
		f->version = 0;
		f->len = 0;
	}

	file_removes++;
	return RR_OK;
}

static uint8_t file_buf[256];

static rr_txlog_entry_t file_entry(uint64_t index, uint8_t op, const char *ext, const char *name,
                                   uint32_t expected, const uint8_t *data, uint32_t len)
{
	rr_extfile_change_t c = {0};
	rr_txlog_entry_t e = {0};
	size_t n = 0;

	c.op = op;
	c.expected_version = expected;
	snprintf(c.ext, sizeof(c.ext), "%s", ext);
	snprintf(c.name, sizeof(c.name), "%s", name);
	c.data = data;
	c.len = len;

	if (rr_extfile_change_encode(&c, file_buf, &n) != RR_OK) {
		n = 0;
	}

	e.index = index;
	e.term = 1;
	e.kind = RR_TXLOG_EXT_FILE;
	e.group_id = GROUP;
	e.payload = file_buf;
	e.payload_len = (uint32_t) n;
	return e;
}

/* An EXT_FILE entry changes a file only when its stored version is the expected one. */
static int test_ext_file(void)
{
	static const uint8_t one[3] = {1, 2, 3};
	static const uint8_t two[2] = {9, 8};
	rr_apply_t *a;
	rr_apply_topic_ops_t ops = {.open_topic = fake_open,
	                            .file_version = fake_file_version,
	                            .file_write = fake_file_write,
	                            .file_remove = fake_file_remove};

	CHECK(new_apply(&a, 0) == 0);
	rr_apply_set_topic_ops(a, &ops);
	memset(fake_files, 0, sizeof(fake_files));
	file_writes = file_removes = fail_file_write = fail_file_version = 0;

	/* A new file is version 1, and each write adds 1. */
	rr_txlog_entry_t e = file_entry(1, RR_EXTFILE_OP_WRITE, "alpha", "schemas", 0, one, 3);

	CHECK(rr_apply_entry(a, &e) == RR_OK && file_writes == 1);
	CHECK(fake_find("alpha", "schemas", 0)->version == 1 &&
	      fake_find("alpha", "schemas", 0)->len == 3);
	e = file_entry(2, RR_EXTFILE_OP_WRITE, "alpha", "schemas", 1, two, 2);
	CHECK(rr_apply_entry(a, &e) == RR_OK && file_writes == 2);
	CHECK(fake_find("alpha", "schemas", 0)->version == 2 &&
	      fake_find("alpha", "schemas", 0)->data[0] == 9);

	/* A stale version, or a create of a file that exists, changes nothing. */
	rr_status_t st = RR_OK;

	e = file_entry(3, RR_EXTFILE_OP_WRITE, "alpha", "schemas", 1, one, 3);
	rr_apply_watch(a, 3);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_applied_index(a) == 3 && file_writes == 2);
	CHECK(rr_apply_watch_result(a, &st) && st == RR_ERR_CONFLICT);
	e = file_entry(4, RR_EXTFILE_OP_WRITE, "alpha", "schemas", 0, one, 3);
	CHECK(rr_apply_entry(a, &e) == RR_OK && file_writes == 2);
	CHECK(fake_find("alpha", "schemas", 0)->version == 2);

	/* Another name and another extension are other files. */
	e = file_entry(5, RR_EXTFILE_OP_WRITE, "alpha", "other", 0, one, 3);
	CHECK(rr_apply_entry(a, &e) == RR_OK && file_writes == 3);
	e = file_entry(6, RR_EXTFILE_OP_WRITE, "beta", "schemas", 0, one, 3);
	CHECK(rr_apply_entry(a, &e) == RR_OK && file_writes == 4);
	CHECK(fake_find("beta", "schemas", 0)->version == 1 &&
	      fake_find("alpha", "other", 0)->version == 1);

	/* A remove needs the version too, and a file that is not there is left alone. */
	e = file_entry(7, RR_EXTFILE_OP_REMOVE, "alpha", "schemas", 1, NULL, 0);
	CHECK(rr_apply_entry(a, &e) == RR_OK && file_removes == 0);
	e = file_entry(8, RR_EXTFILE_OP_REMOVE, "alpha", "schemas", 2, NULL, 0);
	CHECK(rr_apply_entry(a, &e) == RR_OK && file_removes == 1);
	CHECK(fake_find("alpha", "schemas", 0)->version == 0);
	e = file_entry(9, RR_EXTFILE_OP_REMOVE, "alpha", "schemas", 0, NULL, 0);
	CHECK(rr_apply_entry(a, &e) == RR_OK && file_removes == 1);

	/* After a remove the file is new again. */
	e = file_entry(10, RR_EXTFILE_OP_WRITE, "alpha", "schemas", 0, two, 2);
	CHECK(rr_apply_entry(a, &e) == RR_OK && fake_find("alpha", "schemas", 0)->version == 1);

	/* A failed read of the version or write stops the apply, and the file does not change. */
	fail_file_write = 1;
	e = file_entry(11, RR_EXTFILE_OP_WRITE, "alpha", "schemas", 1, one, 3);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_IO && fake_find("alpha", "schemas", 0)->version == 1);
	rr_apply_destroy(a);

	CHECK(new_apply(&a, 0) == 0);
	rr_apply_set_topic_ops(a, &ops);
	fail_file_write = 0;
	fail_file_version = 1;
	e = file_entry(1, RR_EXTFILE_OP_WRITE, "alpha", "x", 0, one, 3);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_IO);
	rr_apply_destroy(a);
	clean();
	return 0;
}

/* Without file ops the entry is ignored, and a bad payload stops the apply. */
static int test_ext_file_edges(void)
{
	static const uint8_t one[3] = {1, 2, 3};
	rr_apply_t *a;

	CHECK(new_apply(&a, 1) == 0);

	rr_txlog_entry_t e = file_entry(1, RR_EXTFILE_OP_WRITE, "alpha", "x", 0, one, 3);

	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_applied_index(a) == 1);

	e = file_entry(2, RR_EXTFILE_OP_WRITE, "alpha", "x", 0, one, 3);
	file_buf[0] = 9;
	CHECK(rr_apply_entry(a, &e) == RR_ERR_CORRUPT && rr_apply_applied_index(a) == 1);
	rr_apply_destroy(a);
	clean();
	return 0;
}

static int state_calls;
static rr_apply_ext_state_t state_last;
static char state_name[64];
static uint32_t state_topic;

static void fake_ext_state(void *ctx, rr_apply_ext_state_t state, const char *ext,
                           uint32_t topic_id)
{
	RR_UNUSED(ctx);
	state_calls++;
	state_last = state;
	snprintf(state_name, sizeof(state_name), "%s", ext);
	state_topic = topic_id;
}

/* No extension is loaded in this test: the flag of each enabled row picks the state. */
static int test_ext_check(void)
{
	rr_apply_t *a;
	rr_apply_topic_ops_t ops = {.open_topic = fake_open,
	                            .ext_blob_write = fake_blob_write,
	                            .ext_blob_remove = fake_blob_remove,
	                            .ext_state = fake_ext_state};

	CHECK(new_apply(&a, 1) == 0);
	rr_apply_set_topic_ops(a, &ops);
	state_calls = 0;
	CHECK(rr_apply_ext_state(a) == RR_APPLY_EXT_OK);

	/* A create with a missing extension without apply hooks: not electable. */
	rr_topic_def_t d = make_def(1, 1, "orders");

	d.ext_count = 1;
	snprintf(d.exts[0].name, sizeof(d.exts[0].name), "plain");
	d.exts[0].flags = 0;

	rr_txlog_entry_t e = topic_entry(1, &d);

	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_ext_state(a) == RR_APPLY_EXT_NOT_ELECTABLE && state_calls == 1);
	CHECK(state_last == RR_APPLY_EXT_NOT_ELECTABLE && strcmp(state_name, "plain") == 0);
	CHECK(state_topic == 1);

	/* A second missing extension with apply hooks: stopped, and it is the one that is named. */
	rr_ext_change_t c = make_change(1, "orders", 1);

	add_row(&c, "plain", RR_TOPIC_EXT_KEEP_BLOB, NULL, 0);
	add_row(&c, "hooked", RR_TOPIC_EXT_APPLY_HOOKS, NULL, 0);
	e = ext_entry(2, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_ext_state(a) == RR_APPLY_EXT_STOPPED && state_calls == 2);
	CHECK(strcmp(state_name, "hooked") == 0);

	/* The same state again tells nobody. */
	CHECK(rr_apply_ext_check(a) == RR_APPLY_EXT_STOPPED && state_calls == 2);

	/* Disable the hooked one: back to not electable. */
	c = make_change(1, "orders", 2);
	add_row(&c, "plain", RR_TOPIC_EXT_KEEP_BLOB, NULL, 0);
	e = ext_entry(3, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_ext_state(a) == RR_APPLY_EXT_NOT_ELECTABLE && state_calls == 3);
	CHECK(strcmp(state_name, "plain") == 0);

	/* Disable every extension: healthy, with an empty name. */
	c = make_change(1, "orders", 3);
	e = ext_entry(4, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_ext_state(a) == RR_APPLY_EXT_OK && state_calls == 4);
	CHECK(state_last == RR_APPLY_EXT_OK && state_name[0] == '\0' && state_topic == 0);

	rr_apply_destroy(a);
	clean();
	return 0;
}

/* A bad TOPIC_EXT payload stops the apply, like any other bad entry. */
static int test_ext_bad_payload(void)
{
	rr_apply_t *a;
	rr_txlog_entry_t e = {0};
	static const uint8_t bad[4] = {9, 0, 0, 0};

	CHECK(new_ext_apply(&a) == 0);

	rr_topic_def_t d = make_def(1, 1, "orders");
	rr_txlog_entry_t ce = topic_entry(1, &d);

	CHECK(rr_apply_entry(a, &ce) == RR_OK);
	e.index = 2;
	e.term = 1;
	e.kind = RR_TXLOG_TOPIC_EXT;
	e.group_id = GROUP;
	e.payload = bad;
	e.payload_len = sizeof(bad);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_CORRUPT);
	rr_apply_destroy(a);
	clean();
	return 0;
}

typedef int (*count_fn)(int);

static int ext_counter(const rr_dl_t *dl, int which)
{
	rr_dl_fn_t fn = NULL;

	if (rr_dl_sym(dl, "rr_test_ext_hook_count", &fn) != RR_OK) {
		return -1000;
	}

	return ((count_fn) fn)(which);
}

/* A loaded extension is told about its own changes only: create, new blob, disable, not a keep. */
static int test_ext_hook(void)
{
	static const uint8_t blob[3] = {1, 2, 3};
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t spec = {EXT_LEADER};
	rr_apply_t *a;
	rr_dl_t dl;

	CHECK(rr_ext_load(&spec, 1, NULL, &m) == RR_OK && m != NULL);
	CHECK(rr_dl_open(EXT_LEADER, &dl) == RR_OK);
	CHECK(new_ext_apply(&a) == 0);

	const int base = ext_counter(&dl, 34);

	/* Create: one call, enabled now, versions 0 to 1. The other extension is not loaded. */
	rr_topic_def_t d = make_def(1, 1, "orders");

	d.ext_count = 2;
	snprintf(d.exts[0].name, sizeof(d.exts[0].name), "test_leader");
	snprintf(d.exts[1].name, sizeof(d.exts[1].name), "other");

	rr_txlog_entry_t e = topic_entry(1, &d);

	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(ext_counter(&dl, 34) == base + 1 && ext_counter(&dl, 35) == 2);
	CHECK(ext_counter(&dl, 37) == 1 && ext_counter(&dl, 38) == 1);

	/* Keep the loaded one as it is and add a blob to the other: the loaded one hears nothing. */
	rr_ext_change_t c = make_change(1, "orders", 1);

	add_row(&c, "test_leader", RR_TOPIC_EXT_KEEP_BLOB, NULL, 0);
	add_row(&c, "other", 0, blob, sizeof(blob));
	e = ext_entry(2, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(ext_counter(&dl, 34) == base + 1);

	/* A stale version is ignored and tells nobody. */
	c = make_change(1, "orders", 1);
	add_row(&c, "test_leader", 0, blob, sizeof(blob));
	e = ext_entry(3, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK && ext_counter(&dl, 34) == base + 1);

	/* A new blob: was and is enabled, the blob is there, versions 2 to 3. */
	c = make_change(1, "orders", 2);
	add_row(&c, "test_leader", 0, blob, sizeof(blob));
	add_row(&c, "other", RR_TOPIC_EXT_KEEP_BLOB, NULL, 0);
	e = ext_entry(4, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(ext_counter(&dl, 34) == base + 2 && ext_counter(&dl, 35) == 15);
	CHECK(ext_counter(&dl, 36) == 3 && ext_counter(&dl, 37) == 203);

	/* Disable: was enabled, now not, versions 3 to 4. */
	c = make_change(1, "orders", 3);
	add_row(&c, "other", RR_TOPIC_EXT_KEEP_BLOB, NULL, 0);
	e = ext_entry(5, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(ext_counter(&dl, 34) == base + 3 && ext_counter(&dl, 35) == 1);
	CHECK(ext_counter(&dl, 37) == 304);

	rr_apply_destroy(a);
	rr_ext_unload(m);
	rr_dl_close(&dl);
	clean();
	return 0;
}

static int blob_read_rc;
static int blob_reads;

static rr_status_t fake_blob_read(void *ctx, uint32_t topic_id, bool encrypted,
                                  const char *ext_name, uint8_t **blob, size_t *len)
{
	static const uint8_t saved[4] = {7, 8, 9, 10};

	blob_reads += ctx == NULL && topic_id != 0 && !encrypted && ext_name != NULL ? 1 : 100;

	if (blob_read_rc != 0) {
		return (rr_status_t) blob_read_rc;
	}

	*blob = rr_alloc(RR_MEM_TXN, sizeof(saved));

	if (*blob == NULL) {
		return RR_ERR_NOMEM;
	}

	memcpy(*blob, saved, sizeof(saved));
	*len = sizeof(saved);
	return RR_OK;
}

typedef void (*result_fn)(int);

/* The result that the test extension returns from on_topic_ext_changed from now on. */
static int set_tce_result(const rr_dl_t *dl, int result)
{
	rr_dl_fn_t fn = NULL;

	CHECK(rr_dl_sym(dl, "rr_test_ext_tce_result", &fn) == RR_OK);
	((result_fn) fn)(result);
	return 0;
}

/* A failed on_topic_ext_changed closes the topic on this node. The apply itself never fails. */
static int test_ext_failed(void)
{
	static const uint8_t blob[3] = {1, 2, 3};
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t spec = {EXT_LEADER};
	rr_apply_t *a;
	rr_topic_def_t def;
	rr_dl_t dl;

	CHECK(rr_ext_load(&spec, 1, NULL, &m) == RR_OK && m != NULL);
	CHECK(rr_dl_open(EXT_LEADER, &dl) == RR_OK);
	CHECK(new_ext_apply(&a) == 0);
	CHECK(!rr_apply_topic_closed(a, 1) && !rr_apply_topic_closed(a, 99));

	/* A create whose call fails: the topic exists and is closed, and the apply went on. */
	CHECK(set_tce_result(&dl, 5) == 0);

	rr_topic_def_t d = make_def(1, 1, "orders");

	d.ext_count = 2;
	snprintf(d.exts[0].name, sizeof(d.exts[0].name), "test_leader");
	snprintf(d.exts[1].name, sizeof(d.exts[1].name), "other");

	rr_txlog_entry_t e = topic_entry(1, &d);

	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_applied_index(a) == 1);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.ext_version == 1);
	CHECK(rr_apply_topic_closed(a, 1));

	/* A change that does not tell the failed extension keeps the topic closed, also after the
	 * rows moved. A kept row is not told, so the extension that works now changes nothing. */
	CHECK(set_tce_result(&dl, 0) == 0);

	rr_ext_change_t c = make_change(1, "orders", 1);

	add_row(&c, "other", 0, blob, sizeof(blob));
	add_row(&c, "test_leader", RR_TOPIC_EXT_KEEP_BLOB, NULL, 0);
	e = ext_entry(2, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.ext_version == 2);
	CHECK(strcmp(def.exts[1].name, "test_leader") == 0);
	CHECK(rr_apply_topic_closed(a, 1));

	/* A call that succeeds opens the topic. */
	c = make_change(1, "orders", 2);
	add_row(&c, "other", RR_TOPIC_EXT_KEEP_BLOB, NULL, 0);
	add_row(&c, "test_leader", 0, blob, sizeof(blob));
	e = ext_entry(3, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK && !rr_apply_topic_closed(a, 1));

	/* It fails again on a new blob. The version still moves: the state is the log's. */
	CHECK(set_tce_result(&dl, 7) == 0);
	c = make_change(1, "orders", 3);
	add_row(&c, "other", RR_TOPIC_EXT_KEEP_BLOB, NULL, 0);
	add_row(&c, "test_leader", 0, blob, 2);
	e = ext_entry(4, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_topic_def(a, 1, &def) == RR_OK && def.ext_version == 4);
	CHECK(rr_apply_topic_closed(a, 1));

	/* A failure while it is told that it was disabled does not close the topic, and the topic
	 * opens, because the failed extension is no longer enabled on it. */
	c = make_change(1, "orders", 4);
	add_row(&c, "other", RR_TOPIC_EXT_KEEP_BLOB, NULL, 0);
	e = ext_entry(5, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK && !rr_apply_topic_closed(a, 1));

	/* A stale entry changes nothing, and the flag of another topic is its own. */
	CHECK(set_tce_result(&dl, 0) == 0);
	CHECK(!rr_apply_topic_closed(a, 2));

	rr_apply_destroy(a);
	rr_ext_unload(m);
	rr_dl_close(&dl);
	clean();
	return 0;
}

/* The restore tells each loaded extension its saved blob, and closes the topic when it cannot. */
static int test_ext_restore(void)
{
	rr_apply_topic_ops_t ops = {.open_topic = fake_open,
	                            .ext_blob_write = fake_blob_write,
	                            .ext_blob_remove = fake_blob_remove,
	                            .ext_blob_read = fake_blob_read,
	                            .ctx = NULL};
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t spec = {EXT_LEADER};
	rr_apply_t *a;
	rr_dl_t dl;

	CHECK(rr_ext_load(&spec, 1, NULL, &m) == RR_OK && m != NULL);
	CHECK(rr_dl_open(EXT_LEADER, &dl) == RR_OK);
	CHECK(new_apply(&a, 1) == 0);
	rr_apply_set_topic_ops(a, &ops);
	blob_read_rc = 0;
	blob_reads = 0;

	rr_topic_def_t d = make_def(1, 1, "orders");

	d.ext_count = 2;
	snprintf(d.exts[0].name, sizeof(d.exts[0].name), "test_leader");
	snprintf(d.exts[1].name, sizeof(d.exts[1].name), "other");

	rr_txlog_entry_t e = topic_entry(1, &d);

	CHECK(rr_apply_entry(a, &e) == RR_OK);

	/* One call for the loaded extension, with the saved blob. The other one is not read. */
	const int base = ext_counter(&dl, 34);

	rr_apply_ext_restore(a);
	CHECK(ext_counter(&dl, 34) == base + 1 && ext_counter(&dl, 35) == 14);
	CHECK(ext_counter(&dl, 36) == 4 && ext_counter(&dl, 37) == 1);
	CHECK(blob_reads == 1 && !rr_apply_topic_closed(a, 1));

	/* No file is an empty blob: the extension is told, with no blob. */
	blob_read_rc = RR_ERR_NOT_FOUND;
	rr_apply_ext_restore(a);
	CHECK(ext_counter(&dl, 34) == base + 2 && ext_counter(&dl, 35) == 6);
	CHECK(ext_counter(&dl, 36) == 0 && !rr_apply_topic_closed(a, 1));

	/* A blob that cannot be read closes the topic and the extension is not told. */
	blob_read_rc = RR_ERR_CORRUPT;
	rr_apply_ext_restore(a);
	CHECK(ext_counter(&dl, 34) == base + 2 && rr_apply_topic_closed(a, 1));

	/* A failed call closes it too, and a later good restore opens it. */
	blob_read_rc = 0;
	CHECK(set_tce_result(&dl, 5) == 0);
	rr_apply_ext_restore(a);
	CHECK(ext_counter(&dl, 34) == base + 3 && rr_apply_topic_closed(a, 1));
	CHECK(set_tce_result(&dl, 0) == 0);
	rr_apply_ext_restore(a);
	CHECK(!rr_apply_topic_closed(a, 1));

	/* A retry tells only the topics that are closed. */
	rr_apply_ext_retry(a);
	CHECK(ext_counter(&dl, 34) == base + 4);
	CHECK(set_tce_result(&dl, 5) == 0);
	rr_apply_ext_restore(a);
	CHECK(set_tce_result(&dl, 0) == 0);
	rr_apply_ext_retry(a);
	CHECK(ext_counter(&dl, 34) == base + 6 && !rr_apply_topic_closed(a, 1));

	/* Without the read op nothing is called. */
	rr_apply_t *b;

	ops.ext_blob_read = NULL;
	CHECK(new_apply(&b, 1) == 0);
	rr_apply_set_topic_ops(b, &ops);
	CHECK(rr_apply_entry(b, &e) == RR_OK);

	const int before = ext_counter(&dl, 34);

	rr_apply_ext_restore(b);
	CHECK(ext_counter(&dl, 34) == before);

	rr_apply_destroy(b);
	rr_apply_destroy(a);
	rr_ext_unload(m);
	rr_dl_close(&dl);
	clean();
	return 0;
}

/* A topic goes to a group that exists, or makes a new one. Anything else is ignored. */
static int test_groups(void)
{
	rr_apply_t *a;
	uint32_t id = 0;

	CHECK(new_apply(&a, 1) == 0);
	CHECK(rr_apply_group_next_id(a) == 2);
	CHECK(rr_apply_group_find(a, "default", &id) == RR_ERR_NOT_FOUND);
	CHECK(rr_apply_group_seed_default(a) == RR_OK && rr_apply_group_seed_default(a) == RR_OK);
	CHECK(rr_apply_group_count(a) == 1 && rr_apply_group_next_id(a) == 2);
	CHECK(rr_apply_group_find(a, "default", &id) == RR_OK && id == 1);

	const rr_meta_group_t *row = rr_apply_group_row(a, 1);

	CHECK(row != NULL && row == rr_apply_group_at(a, 0) && row->changed_index == 0);
	CHECK(row->place.flags == RR_GROUP_FLAG_ALL_NODES && row->place.members.count == 0);

	struct {
		uint32_t group;
		const char *new_name;
		bool made;
	} c[] = {{2, "", false},        {2, "billing", true},  {2, "other", false},
	         {3, "billing", false}, {3, "default", false}, {2, "", true},
	         {1, "", true}};
	size_t topics = 0;

	for (uint32_t i = 0; i < 7; i++) {
		char name[16];
		size_t len = 0;

		snprintf(name, sizeof(name), "t%u", (unsigned) i);

		rr_topic_def_t d = make_def(i + 1, 1, name);
		rr_txlog_entry_t e = topic_entry(i + 1, &d);

		d.group_id = c[i].group;
		CHECK(rr_topic_create_encode(&d, c[i].new_name, pay, &len) == RR_OK);
		e.payload_len = (uint32_t) len;
		CHECK(rr_apply_entry(a, &e) == RR_OK);
		topics += c[i].made ? 1 : 0;
		CHECK(rr_apply_topic_count(a) == topics);
	}

	CHECK(rr_apply_group_count(a) == 2 && rr_apply_group_next_id(a) == 3);
	CHECK(rr_apply_group_at(a, 0)->id == 1 && rr_apply_group_at(a, 1)->id == 2);
	CHECK(rr_apply_group_find(a, "billing", &id) == RR_OK && id == 2);

	/* Group 2 has t1 and t5, the default group has t6. The last drop of group 2 deletes it. */
	static const uint32_t drops[3] = {2, 7, 6};

	for (uint32_t i = 0; i < 3; i++) {
		rr_drop_t d = {.topic_id = drops[i]};
		size_t len = 0;

		snprintf(d.name, sizeof(d.name), "t%u", (unsigned) (drops[i] - 1));
		CHECK(!rr_apply_group_deleted(a, 2));
		CHECK(rr_drop_encode(&d, pay, &len) == RR_OK);

		rr_txlog_entry_t e = {.index = 8 + i,
		                      .kind = RR_TXLOG_TOPIC_DROP,
		                      .group_id = 1,
		                      .payload = pay,
		                      .payload_len = (uint32_t) len};

		CHECK(rr_apply_entry(a, &e) == RR_OK);
	}

	CHECK(rr_apply_topic_count(a) == 0 && rr_apply_group_count(a) == 1);
	CHECK(rr_apply_group_row(a, 1) != NULL);
	CHECK(rr_apply_group_deleted(a, 2) && rr_apply_group_next_id(a) == 3);
	CHECK(!rr_apply_group_deleted(a, 0) && !rr_apply_group_deleted(a, 1));
	CHECK(!rr_apply_group_deleted(a, 3));
	CHECK(rr_apply_group_find(a, "billing", &id) == RR_ERR_NOT_FOUND);
	rr_apply_destroy(a);
	clean();
	return 0;
}

/* The default group's row goes in front of the rows that exist and a checkpoint keeps it. */
static int test_default_group_row(void)
{
	rr_apply_t *a;
	rr_apply_t *b;
	rr_topic_def_t d = make_def(1, 1, "t");
	rr_txlog_entry_t e = topic_entry(1, &d);
	size_t len = 0;

	CHECK(new_apply(&a, 1) == 0);
	d.group_id = 2;
	CHECK(rr_topic_create_encode(&d, "billing", pay, &len) == RR_OK);
	e.payload_len = (uint32_t) len;
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_group_count(a) == 1);
	CHECK(rr_apply_group_seed_default(a) == RR_OK);
	CHECK(rr_apply_group_count(a) == 2 && rr_apply_group_next_id(a) == 3);
	CHECK(rr_apply_group_at(a, 0)->id == 1 && rr_apply_group_at(a, 1)->id == 2);
	CHECK(strcmp(rr_apply_group_at(a, 0)->name, "default") == 0);
	CHECK(strcmp(rr_apply_group_at(a, 1)->name, "billing") == 0);

	rr_meta_t m;

	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK);
	CHECK(m.group_count == 2 && m.groups[0].id == 1 && m.group_id_hwm == 2);
	CHECK(rr_apply_create(1, segment_buf, &b) == RR_OK);
	CHECK(rr_apply_group_load(b, &m) == RR_OK && rr_apply_group_count(b) == 2);
	CHECK(rr_apply_group_seed_default(b) == RR_OK && rr_apply_group_count(b) == 2);
	CHECK(rr_apply_group_at(b, 0)->id == 1 && rr_apply_group_next_id(b) == 3);
	rr_meta_free(&m);
	rr_apply_destroy(b);
	rr_apply_destroy(a);
	clean();
	return 0;
}

static uint8_t entry_buf[RR_GROUP_SET_MAX_BYTES + RR_CONFIG_PAYLOAD_MAX_BYTES];

static rr_txlog_entry_t config_entry(uint64_t index, rr_config_op_t op, int32_t id)
{
	rr_config_change_t c = {.op = op, .node_id = id};
	rr_txlog_entry_t e = {.index = index, .term = 1, .kind = RR_TXLOG_CONFIG, .group_id = GROUP};
	size_t len = 0;

	if (op == RR_CONFIG_ADD_NONVOTING) {
		c.port = 7000;
		snprintf(c.host, sizeof(c.host), "n%d", (int) id);
	}

	if (rr_config_payload_encode(&c, entry_buf, &len) != RR_OK) {
		len = 0;
	}

	e.payload = entry_buf;
	e.payload_len = (uint32_t) len;
	return e;
}

/* ids and voters as two strings of the same length: "123", "VV-" for 1 and 2 voting. */
static rr_group_set_t group_set(uint32_t group, uint64_t base, uint8_t flags, const char *ids,
                                const char *votes)
{
	rr_group_set_t s;

	memset(&s, 0, sizeof(s));
	s.group_id = group;
	s.base_index = base;
	s.place.flags = flags;

	for (size_t i = 0; ids[i] != '\0'; i++) {
		if (rr_group_members_put(&s.place.members, (uint32_t) (ids[i] - '0'), votes[i] == 'V') !=
		    RR_OK) {
			s.group_id = 0;
		}
	}

	return s;
}

static rr_txlog_entry_t set_entry(uint64_t index, const rr_group_set_t *s)
{
	rr_txlog_entry_t e = {.index = index, .term = 1, .kind = RR_TXLOG_GROUP_SET, .group_id = 0};
	size_t len = 0;

	if (rr_group_set_encode(s, entry_buf, &len) != RR_OK) {
		len = 0;
	}

	e.payload = entry_buf;
	e.payload_len = (uint32_t) len;
	return e;
}

static int row_is(const rr_apply_t *a, uint64_t changed, uint8_t flags, const char *ids,
                  const char *votes)
{
	const rr_meta_group_t *row = rr_apply_group_row(a, 2);
	rr_group_set_t want = group_set(2, 0, flags, ids, votes);

	return row != NULL && row->changed_index == changed && row->place.flags == flags &&
	       row->place.members.count == want.place.members.count &&
	       row->place.members.voters == want.place.members.voters &&
	       memcmp(row->place.members.ids, want.place.members.ids, sizeof(want.place.members.ids)) ==
	           0;
}

static int apply_set(rr_apply_t *a, uint64_t index, rr_group_set_t s)
{
	rr_txlog_entry_t e = set_entry(index, &s);

	CHECK(e.payload_len > 0 && rr_apply_entry(a, &e) == RR_OK);
	return 0;
}

/* A FOUNDING_LIST entry of ids with votes ('V' votes), as group_set builds its members. */
static rr_txlog_entry_t founding_entry(uint64_t index, uint64_t base, const char *ids,
                                       const char *votes)
{
	rr_txlog_entry_t e = {
	    .index = index, .term = 1, .kind = RR_TXLOG_FOUNDING_LIST, .group_id = GROUP};
	rr_founding_t f = {.base_index = base, .members = group_set(2, 0, 0, ids, votes).place.members};
	size_t len = 0;

	if (rr_founding_encode(&f, entry_buf, &len) != RR_OK) {
		len = 0;
	}

	e.payload = entry_buf;
	e.payload_len = (uint32_t) len;
	return e;
}

static int members_are(const rr_apply_t *a, const char *ids, const char *votes)
{
	const rr_group_members_t *c = rr_apply_members(a);
	rr_group_members_t want = group_set(2, 0, 0, ids, votes).place.members;

	return c->count == want.count && c->voters == want.voters &&
	       memcmp(c->ids, want.ids, sizeof(want.ids)) == 0;
}

/*
 * A joiner starts from its join-time list, itself included, and the FOUNDING_LIST entry sets the
 * true list. A stale base, a second list and a payload that does not decode are each refused.
 */
static int test_founding_list(void)
{
	rr_apply_t *a;
	rr_meta_t m;

	CHECK(new_apply(&a, 1) == 0);
	rr_meta_init(&m, GROUP);
	m.member_count = 4;

	for (uint32_t k = 0; k < 4; k++) {
		m.members[k].id = k + 1;
		m.members[k].voting = k < 3;
	}

	CHECK(rr_apply_group_load(a, &m) == RR_OK);
	CHECK(rr_apply_founded_index(a) == 0 && rr_apply_members_changed_index(a) == 0);
	CHECK(members_are(a, "1234", "VVV-"));

	/* Index 1: a stale base is refused and changes nothing. */
	rr_txlog_entry_t e = founding_entry(1, 7, "123", "VVV");

	CHECK(e.payload_len > 0 && rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_founded_index(a) == 0 && members_are(a, "1234", "VVV-"));

	e = founding_entry(2, 0, "123", "VVV");
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_founded_index(a) == 2 && members_are(a, "123", "VVV"));

	/* The CONFIG that adds the joiner moves the changed index; a second list is refused. */
	e = config_entry(3, RR_CONFIG_ADD_NONVOTING, 4);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_members_changed_index(a) == 3);
	CHECK(members_are(a, "1234", "VVV-"));
	e = founding_entry(4, 3, "12", "VV");
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_founded_index(a) == 2 && members_are(a, "1234", "VVV-"));

	/* Both indexes survive the checkpoint and a later load. */
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK);
	CHECK(m.founded_index == 2 && m.members_changed_index == 3);

	rr_apply_t *b;

	CHECK(rr_apply_create(m.applied_index, segment_buf, &b) == RR_OK);
	CHECK(rr_apply_group_load(b, &m) == RR_OK);
	CHECK(rr_apply_founded_index(b) == 2 && rr_apply_members_changed_index(b) == 3);
	CHECK(members_are(b, "1234", "VVV-"));
	rr_apply_destroy(b);

	/* A length that does not match the count stops the apply. */
	rr_txlog_entry_t bad = founding_entry(5, 3, "123", "VVV");

	bad.payload_len = RR_FOUNDING_FIXED_BYTES;
	CHECK(rr_apply_entry(a, &bad) == RR_ERR_CORRUPT);

	rr_meta_free(&m);
	rr_apply_destroy(a);
	clean();
	return 0;
}

/* The member list follows the CONFIG entries, from the founding list of a new log. */
static int test_members_follow_config(void)
{
	rr_apply_t *a;
	rr_meta_t m;

	CHECK(new_apply(&a, 1) == 0);
	rr_meta_init(&m, GROUP);
	m.member_count = 2;
	m.members[0].id = 3;
	m.members[0].voting = 1;
	m.members[1].id = 1;
	CHECK(rr_apply_group_load(a, &m) == RR_OK);

	const rr_group_members_t *c = rr_apply_members(a);

	CHECK(c->count == 2 && c->ids[0] == 1 && c->ids[1] == 3 && c->voters == 2);

	rr_txlog_entry_t e = config_entry(1, RR_CONFIG_ADD_NONVOTING, 2);

	CHECK(rr_apply_entry(a, &e) == RR_OK && c->count == 3 && c->voters == 4);
	e = config_entry(2, RR_CONFIG_PROMOTE, 2);
	CHECK(rr_apply_entry(a, &e) == RR_OK && c->voters == 6);
	e = config_entry(3, RR_CONFIG_REMOVE, 3);
	CHECK(rr_apply_entry(a, &e) == RR_OK && c->count == 2 && c->voters == 2);
	CHECK(c->ids[0] == 1 && c->ids[1] == 2);

	CHECK(rr_apply_checkpoint(a, &m) == RR_OK);
	CHECK(m.applied_members.count == 2 && m.applied_members.ids[1] == 2);
	CHECK(m.applied_members.voters == 2);

	/* A later log starts from the applied list, not from the Raft view in members. */
	rr_apply_t *b;

	CHECK(rr_apply_create(m.applied_index, segment_buf, &b) == RR_OK);
	CHECK(rr_apply_group_load(b, &m) == RR_OK);
	CHECK(rr_apply_members(b)->count == 2 && rr_apply_members(b)->ids[1] == 2);
	rr_apply_destroy(b);

	e = config_entry(4, RR_CONFIG_REMOVE, 1);
	e.payload_len = 3;
	CHECK(rr_apply_entry(a, &e) == RR_ERR_CORRUPT);
	rr_meta_free(&m);
	rr_apply_destroy(a);
	clean();
	return 0;
}

/* Each rule of a GROUP_SET: a refused row changes nothing and is not an error. */
static int test_group_set(void)
{
	rr_apply_t *a;
	rr_meta_t m;
	uint64_t i = 1;

	CHECK(new_apply(&a, 1) == 0);
	rr_meta_init(&m, GROUP);
	m.member_count = 3;

	for (uint32_t k = 0; k < 3; k++) {
		m.members[k].id = k + 1;
		m.members[k].voting = 1;
	}

	CHECK(rr_apply_group_load(a, &m) == RR_OK);

	rr_topic_def_t d = make_def(1, 1, "t1");
	rr_txlog_entry_t e = topic_entry(i++, &d);
	size_t len = 0;

	d.group_id = 2;
	CHECK(rr_topic_create_encode(&d, "billing", pay, &len) == RR_OK);
	e.payload_len = (uint32_t) len;
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(row_is(a, 1, RR_GROUP_FLAG_ALL_NODES, "", ""));

	/* Refused before the founding list is applied. */
	CHECK(apply_set(a, i++, group_set(2, 1, 0, "123", "VVV")) == 0);
	CHECK(row_is(a, 1, RR_GROUP_FLAG_ALL_NODES, "", ""));
	e = founding_entry(i++, 0, "123", "VVV");
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_founded_index(a) == i - 1);

	/* The same nodes made explicit: no node changes. */
	uint64_t first = i;

	CHECK(apply_set(a, i, group_set(2, 1, 0, "123", "VVV")) == 0);
	CHECK(row_is(a, i++, 0, "123", "VVV"));

	rr_txlog_entry_t add4 = config_entry(i++, RR_CONFIG_ADD_NONVOTING, 4);

	CHECK(rr_apply_entry(a, &add4) == RR_OK);

	/* Refused: stale base, no row, the default group, a non-member, two changes, a voter out. */
	rr_group_set_t refused[] = {
	    group_set(2, 1, 0, "1234", "VVV-"),
	    group_set(9, first, 0, "1234", "VVV-"),
	    group_set(1, first, 0, "1234", "VVV-"),
	    group_set(2, first, 0, "1235", "VVV-"),
	    group_set(2, first, 0, "1234", "VV--"),
	    group_set(2, first, 0, "12", "VV"),
	    group_set(2, first, RR_GROUP_FLAG_ALL_NODES, "", ""),
	};

	refused[6].place.preferred_leader = 4;

	for (size_t k = 0; k < sizeof(refused) / sizeof(refused[0]); k++) {
		CHECK(apply_set(a, i++, refused[k]) == 0);
		CHECK(row_is(a, first, 0, "123", "VVV"));
	}

	/* Add a learner, promote it, demote it, take it out: one node each time. */
	CHECK(apply_set(a, i, group_set(2, first, 0, "1234", "VVV-")) == 0);
	CHECK(row_is(a, i, 0, "1234", "VVV-"));

	uint64_t base = i++;

	CHECK(apply_set(a, i, group_set(2, base, 0, "1234", "VVVV")) == 0);
	CHECK(row_is(a, i, 0, "1234", "VVVV"));
	base = i++;
	CHECK(apply_set(a, i, group_set(2, base, 0, "1234", "VVV-")) == 0);
	CHECK(row_is(a, i, 0, "1234", "VVV-"));
	base = i++;
	CHECK(apply_set(a, i, group_set(2, base, 0, "123", "VVV")) == 0);
	CHECK(row_is(a, i, 0, "123", "VVV"));
	base = i++;

	/* Back to all_nodes adds node 4 as a learner: one change, and the preferred leader votes. */
	rr_group_set_t all = group_set(2, base, RR_GROUP_FLAG_ALL_NODES, "", "");

	all.place.preferred_leader = 3;
	CHECK(apply_set(a, i, all) == 0);
	CHECK(row_is(a, i, RR_GROUP_FLAG_ALL_NODES, "", ""));
	CHECK(rr_apply_group_row(a, 2)->place.preferred_leader == 3);
	base = i++;

	/* A node that left the cluster cannot be listed. */
	rr_txlog_entry_t rm4 = config_entry(i++, RR_CONFIG_REMOVE, 4);

	CHECK(rr_apply_entry(a, &rm4) == RR_OK);
	CHECK(apply_set(a, i++, group_set(2, base, RR_GROUP_FLAG_ALL_NODES, "4", "V")) == 0);
	CHECK(row_is(a, base, RR_GROUP_FLAG_ALL_NODES, "", ""));

	/* The row and its changed index survive the checkpoint. */
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK);
	CHECK(m.group_count == 1 && m.groups[0].changed_index == base);
	CHECK(m.groups[0].place.flags == RR_GROUP_FLAG_ALL_NODES);

	/* A GROUP_SET that does not decode stops the apply. */
	rr_txlog_entry_t bad = set_entry(i, &all);

	bad.payload_len = 5;
	CHECK(rr_apply_entry(a, &bad) == RR_ERR_CORRUPT);
	rr_meta_free(&m);
	rr_apply_destroy(a);
	clean();
	return 0;
}

/* A partition of one message per file: each message after the first rolls. Topic 1, "orders". */
static int new_sealing_apply(rr_apply_t **a, rr_topic_def_t *d)
{
	rr_apply_topic_ops_t ops = {.open_topic = fake_open,
	                            .roll = fake_roll,
	                            .detach = fake_detach,
	                            .drop = fake_drop,
	                            .start_seal = fake_start_seal};

	*d = make_def(1, 1, "orders");
	d->segment_bytes = 1;
	CHECK(new_apply(a, 0) == 0);
	rr_apply_set_topic_ops(*a, &ops);
	roll_calls = 0;
	fail_roll = 0;
	fail_index = 0;
	fail_start = 0;
	fail_drop = 0;
	fail_detach = 0;
	index_calls = 0;
	index_top = 0;
	index_last = 0;
	no_handle = 0;
	bad_base = 0;

	rr_txlog_entry_t e = topic_entry(1, d);

	CHECK(rr_apply_entry(*a, &e) == RR_OK);
	return 0;
}

/* 1 when a message with this key at this log index is dropped as a repeat, 0 when it is kept. */
static int repeat(rr_apply_t *a, uint64_t index, uint8_t key)
{
	uint32_t dropped = 0;
	bool rejected = false;
	rr_txlog_entry_t e = commit_entry_key(index, 1, key);

	if (rr_apply_entry(a, &e) != RR_OK) {
		return -1;
	}

	return rr_apply_take_result(a, index, &dropped, &rejected) && dropped == 1;
}

/*
 * While a job holds the ids of a sealed file, they stay taken above the first sequence and are free
 * below it. The index of a file that fell out of the window is not kept at the end of the job.
 */
static int test_seal_job_window(void)
{
	rr_apply_t *a;
	rr_topic_def_t d;
	uint64_t seq = 0;

	CHECK(new_sealing_apply(&a, &d) == 0);

	/* Key 2 is sequence 1 in the first file. Key 3 rolls it: both ids go to the job. */
	CHECK(repeat(a, 2, 2) == 0 && repeat(a, 3, 3) == 0);
	CHECK(roll_calls == 1 && job_count == 1);
	CHECK(repeat(a, 4, 2) == 1 && repeat(a, 5, 3) == 1);

	rr_detach_t cut = {.topic_id = 1, .first_seq = 2, .part_count = 1, .floors = {0}};
	rr_txlog_entry_t e = detach_entry(6, &cut);

	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(repeat(a, 7, 2) == 0 && repeat(a, 8, 3) == 1);

	/* The second file rolls while the job runs, and waits for its own job without a handle. */
	CHECK(roll_calls == 2 && rr_apply_topic_next_seq(a, 1, &seq) == RR_OK && seq == 4);
	CHECK(job_count == 1 && rr_apply_seal_waits(a, 1, 0, 1) && !rr_apply_seal_waits(a, 1, 0, 0));
	CHECK(run_job(a, 0) == RR_OK && index_calls == 1 && index_last == 1);
	CHECK(job_count == 1 && no_handle == 1 && jobs[0].base == 1 && jobs[0].below == 3);
	CHECK(!rr_apply_seal_waits(a, 1, 0, 1));

	/* The index of key 2 at sequence 1 is below the window: only the memory set answers now. */
	CHECK(repeat(a, 9, 2) == 1 && repeat(a, 10, 3) == 1);
	CHECK(repeat(a, 11, 4) == 0 && roll_calls == 3 && job_count == 1);
	CHECK(rr_apply_seal_waits(a, 1, 0, 2));
	CHECK(repeat(a, 12, 2) == 1 && repeat(a, 13, 3) == 1 && repeat(a, 14, 4) == 1);

	/* Each index holds the ids of its own file only: key 3, then key 2 that the job handed back. */
	CHECK(run_job(a, 0) == RR_OK && index_calls == 2 && index_last == 1 && job_count == 1);
	CHECK(jobs[0].base == 2 && jobs[0].below == 4 && index_top == 2);
	CHECK(run_job(a, 0) == RR_OK && index_calls == 3 && index_last == 1 && job_count == 0);
	CHECK(index_top == 3 && !bad_base);
	CHECK(repeat(a, 15, 2) == 1 && repeat(a, 16, 3) == 1 && repeat(a, 17, 4) == 1);

	rr_apply_destroy(a);
	clean();
	return 0;
}

/* A message of the new file that fell below the window while the job ran is not kept. */
static int test_seal_job_straddler_below(void)
{
	rr_apply_t *a;
	rr_topic_def_t d;

	CHECK(new_sealing_apply(&a, &d) == 0);

	/* Key 3 at sequence 2 starts the second file, and the job holds it with key 2. */
	CHECK(repeat(a, 2, 2) == 0 && repeat(a, 3, 3) == 0 && job_count == 1);

	rr_detach_t cut = {.topic_id = 1, .first_seq = 3, .part_count = 1, .floors = {0}};
	rr_txlog_entry_t e = detach_entry(4, &cut);

	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(run_jobs(a) == 1);
	CHECK(repeat(a, 5, 3) == 0 && repeat(a, 6, 2) == 0);

	rr_apply_destroy(a);
	drop_jobs();
	clean();
	return 0;
}

/* A failed start keeps the ids in memory, and the next roll hands them over with the new ones. */
static int test_seal_start_fails(void)
{
	rr_apply_t *a;
	rr_topic_def_t d;

	CHECK(new_sealing_apply(&a, &d) == 0);
	fail_start = 1;
	CHECK(repeat(a, 2, 2) == 0 && repeat(a, 3, 3) == 0 && repeat(a, 4, 4) == 0);
	CHECK(roll_calls == 2 && job_count == 0);
	CHECK(repeat(a, 5, 2) == 1 && repeat(a, 6, 3) == 1);
	fail_start = 0;
	CHECK(repeat(a, 7, 5) == 0 && roll_calls == 3 && job_count == 1);
	CHECK(run_jobs(a) == 1 && index_ids > 0);
	CHECK(repeat(a, 8, 2) == 1 && repeat(a, 9, 3) == 1 && repeat(a, 10, 4) == 1);
	CHECK(repeat(a, 11, 5) == 1);

	rr_apply_destroy(a);
	clean();
	return 0;
}

/*
 * Files that wait for a job whose next start is refused give their ids to the next job that runs.
 * Waiting files are freed when their topic is dropped and when the apply is destroyed.
 */
static int test_seal_waiting_files(void)
{
	rr_apply_t *a;
	rr_topic_def_t d;

	CHECK(new_sealing_apply(&a, &d) == 0);

	/* Keys 2 to 5 at sequences 1 to 4, one file each: the files at 1 and 2 wait behind job 1. */
	CHECK(repeat(a, 2, 2) == 0 && repeat(a, 3, 3) == 0 && repeat(a, 4, 4) == 0);
	CHECK(repeat(a, 5, 5) == 0 && roll_calls == 3 && job_count == 1);
	CHECK(rr_apply_seal_waits(a, 1, 0, 1) && rr_apply_seal_waits(a, 1, 0, 2));
	CHECK(!rr_apply_seal_waits(a, 1, 1, 1) && !rr_apply_seal_waits(a, 2, 0, 1));

	fail_start = 1;
	CHECK(run_job(a, 0) == RR_OK && job_count == 0 && index_last == 1);
	CHECK(!rr_apply_seal_waits(a, 1, 0, 1) && !rr_apply_seal_waits(a, 1, 0, 2));
	CHECK(repeat(a, 6, 3) == 1 && repeat(a, 7, 4) == 1 && repeat(a, 8, 5) == 1);

	/* Key 6 rolls the file at 3: its job also indexes keys 3 and 4 of the refused files. */
	fail_start = 0;
	CHECK(repeat(a, 9, 6) == 0 && roll_calls == 4 && job_count == 1 && jobs[0].base == 3);
	CHECK(jobs[0].old != NULL && run_jobs(a) == 1 && index_last == 3 && index_top == 4);
	CHECK(repeat(a, 10, 3) == 1 && repeat(a, 11, 4) == 1 && repeat(a, 12, 5) == 1);

	/* A drop frees the waiting files; the job of the dropped topic ends as not found. */
	CHECK(repeat(a, 13, 7) == 0 && repeat(a, 14, 8) == 0 && job_count == 1);
	CHECK(rr_apply_seal_waits(a, 1, 0, 5));

	rr_txlog_entry_t e = drop_entry(15, 1, "orders");

	CHECK(rr_apply_entry(a, &e) == RR_OK && !rr_apply_seal_waits(a, 1, 0, 5));
	CHECK(run_jobs(a) == 1 && job_count == 0 && !bad_base);

	/* Files still waiting when the apply is destroyed. */
	rr_topic_def_t again = make_def(2, 1, "orders");

	again.segment_bytes = 1;
	e = topic_entry(16, &again);
	CHECK(rr_apply_entry(a, &e) == RR_OK);

	for (uint8_t k = 2; k <= 5; k++) {
		e = commit_entry_key(15u + k, 2, k);
		CHECK(rr_apply_entry(a, &e) == RR_OK);
	}

	CHECK(job_count == 1 && rr_apply_seal_waits(a, 2, 0, 1));
	rr_apply_destroy(a);
	drop_jobs();
	clean();
	return 0;
}

/*
 * The apply never frees a set that a job holds: not on a drop, not when it is destroyed. A job of a
 * dropped topic ends with RR_ERR_NOT_FOUND, even when a topic of the same name exists again.
 */
static int test_seal_job_outlives_topic(void)
{
	rr_apply_t *a;
	rr_topic_def_t d;

	CHECK(new_sealing_apply(&a, &d) == 0);
	CHECK(repeat(a, 2, 2) == 0 && repeat(a, 3, 3) == 0 && job_count == 1);

	rr_txlog_entry_t e = drop_entry(4, 1, "orders");

	CHECK(rr_apply_entry(a, &e) == RR_OK);

	rr_topic_def_t again = make_def(2, 1, "orders");

	again.segment_bytes = 1;
	e = topic_entry(5, &again);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_seal_done(a, 1, 0, jobs[0].ids, NULL, NULL, 0) == RR_ERR_NOT_FOUND);
	CHECK(rr_apply_seal_done(a, 2, 0, jobs[0].ids, NULL, NULL, 0) == RR_ERR_NOT_FOUND);
	CHECK(run_jobs(a) == 1 && job_count == 0 && index_calls == 1);

	/* A job still held when the apply is destroyed. */
	e = commit_entry_key(6, 2, 2);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	e = commit_entry_key(7, 2, 3);
	CHECK(rr_apply_entry(a, &e) == RR_OK && job_count == 1);
	rr_apply_destroy(a);
	drop_jobs();
	clean();
	return 0;
}

/* Payloads that queued runs still read: one buffer per log index. */
static uint8_t kept_pay[16][256];

static rr_txlog_entry_t kept_commit(uint64_t index, uint32_t topic_id)
{
	rr_txlog_entry_t e = commit_entry(index, topic_id);

	if (index < 16 && e.payload_len <= sizeof(kept_pay[0])) {
		memcpy(kept_pay[index], e.payload, e.payload_len);
		e.payload = kept_pay[index];
	} else {
		e.payload_len = 0;
	}

	return e;
}

static _Atomic uint64_t writer_clock_us = 1;

static rr_status_t writer_now(uint64_t *us)
{
	*us = atomic_load(&writer_clock_us);
	return RR_OK;
}

#ifdef RR_TEST_HOOKS
static _Atomic uint32_t writer_fails;

/* The next writer_fails runs find the disk full. */
static rr_status_t writer_fail(void *ctx)
{
	uint32_t n = atomic_load(&writer_fails);

	(void) ctx;

	while (n != 0) {
		if (atomic_compare_exchange_weak(&writer_fails, &n, n - 1u)) {
			return RR_ERR_NOSPACE;
		}
	}

	return RR_OK;
}
#endif

/* Two writers in manual mode: queued items run only in a drain. */
static rr_status_t start_manual(rr_apply_t *a)
{
	rr_apply_writers_config_t wc = {.count = 2, .manual = true, .now = writer_now};

#ifdef RR_TEST_HOOKS
	wc.test_fail = writer_fail;
#endif

	return rr_apply_writers_start(a, &wc);
}

/*
 * A topic added while runs are queued goes to the writers behind them, without a wait, and a sync
 * that was queued before it reports the table it had: sizes by topic and partition.
 */
static int test_writers_add_queued(void)
{
	rr_apply_t *a;
	rr_topic_def_t d1 = make_def(1, 2, "orders");
	rr_topic_def_t d2 = make_def(2, 2, "refunds");
	rr_txlog_entry_t e = topic_entry(1, &d1);
	uint64_t index = 0;
	bool ready = false;
	rr_meta_t m;

	CHECK(new_apply(&a, 1) == 0);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(start_manual(a) == RR_OK);

	for (uint64_t i = 2; i <= 3; i++) {
		e = kept_commit(i, 1);
		CHECK(rr_apply_entry(a, &e) == RR_OK);
	}

	CHECK(rr_apply_written_index(a) == 1);
	CHECK(rr_apply_checkpoint_begin(a, &index) == RR_OK && index == 3);

	e = topic_entry(4, &d2);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_written_index(a) == 1);
	e = kept_commit(5, 2);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_written_index(a) == 1);
	CHECK(rr_apply_checkpoint_poll(a, &ready) == RR_OK && !ready);

	CHECK(rr_apply_writers_drain(a) == RR_OK && rr_apply_written_index(a) == 5);
	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint_finish(a, &m) == RR_OK);
	CHECK(m.topic_count == 1 && m.topics[0].topic_id == 1);

	/* open_segs: topic 1 partitions 0 and 1, then topic 2. */
	for (uint32_t p = 0; p < 2; p++) {
		CHECK(m.topics[0].active_bytes[p] == rr_segment_size_bytes(open_segs[p]));
	}

	rr_meta_free(&m);
	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK && m.topic_count == 2);

	uint64_t total = 0;

	for (uint32_t t = 0; t < 2; t++) {
		for (uint32_t p = 0; p < 2; p++) {
			CHECK(m.topics[t].active_bytes[p] == rr_segment_size_bytes(open_segs[t * 2 + p]));
		}
	}

	total = m.topics[1].active_bytes[0] + m.topics[1].active_bytes[1];
	CHECK(total > 0);
	rr_meta_free(&m);
	rr_apply_destroy(a);
	clean();
	return 0;
}

/* An extension change reaches the writers in order: a roll queued before it has the old set. */
static int test_writers_ext_queued(void)
{
	rr_apply_t *a;
	rr_topic_def_t d;

	CHECK(new_rolling_apply(&a, &d) == 0);

	rr_txlog_entry_t e = topic_entry(1, &d);

	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(start_manual(a) == RR_OK);

	for (uint64_t i = 2; i <= 3; i++) {
		e = kept_commit(i, 1);
		CHECK(rr_apply_entry(a, &e) == RR_OK);
	}

	rr_ext_change_t c = make_change(1, "orders", 1);

	add_row(&c, "other", 0, NULL, 0);
	e = ext_entry(4, &c);
	CHECK(rr_apply_entry(a, &e) == RR_OK && roll_calls == 0);
	e = kept_commit(5, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK && roll_calls == 0);

	CHECK(rr_apply_writers_drain(a) == RR_OK && roll_calls == 2);
	CHECK(roll_ext_version[0] == 1 && roll_ext_version[1] == 2);
	CHECK(roll_ext_count[0] == 0 && roll_ext_count[1] == 1);
	rr_apply_destroy(a);
	clean();
	return 0;
}

/*
 * A DETACH deletes its files once every writer of a partition with a floor passed the entry: not
 * at the apply, not at the first writer. A checkpoint begun after it is ready only after the
 * delete.
 */
static int test_writers_detach_waits(void)
{
	rr_apply_t *a;
	rr_apply_topic_ops_t ops = {.open_topic = fake_open, .detach = fake_detach, .ctx = NULL};
	rr_topic_def_t d = make_def(1, 2, "orders");
	rr_txlog_entry_t e = topic_entry(1, &d);
	uint64_t index = 0;
	bool ready = false;

	CHECK(new_apply(&a, 0) == 0);
	rr_apply_set_topic_ops(a, &ops);
	detach_count = 0;
	detach_index = 0;
	fail_detach = 0;
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(start_manual(a) == RR_OK);

	for (uint64_t i = 2; i <= 5; i++) {
		e = kept_commit(i, 1);
		CHECK(rr_apply_entry(a, &e) == RR_OK);
	}

	/* Partition 0 is on writer 1, partition 1 on writer 0. */
	rr_detach_t cut = {.topic_id = 1, .first_seq = 3, .part_count = 2, .floors = {2, 2}};

	e = detach_entry(6, &cut);
	CHECK(rr_apply_entry(a, &e) == RR_OK && first_of(a, 1) == 3);
	CHECK(detach_count == 0 && rr_apply_detach_pending(a));
	CHECK(rr_apply_checkpoint_begin(a, &index) == RR_OK && index == 6);
	CHECK(rr_apply_writers_poll(a) == RR_OK && detach_count == 0);

#ifdef RR_TEST_HOOKS
	/* One writer stalls on its first run; the other passes the entry. */
	atomic_store(&writer_fails, 1u);
	CHECK(rr_apply_writers_drain(a) == RR_ERR_NOSPACE);
	CHECK(detach_count == 0 && rr_apply_detach_pending(a));
	CHECK(rr_apply_checkpoint_poll(a, &ready) == RR_OK && !ready);
	atomic_fetch_add(&writer_clock_us, (uint64_t) RR_APPLY_WRITER_RETRY_MS * 1000u);
#endif

	CHECK(rr_apply_writers_drain(a) == RR_OK);
	CHECK(detach_count == 2 && detach_index == 6 && !rr_apply_detach_pending(a));
	CHECK(rr_apply_checkpoint_poll(a, &ready) == RR_OK && ready);

	rr_meta_t m;

	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint_finish(a, &m) == RR_OK && m.topics[0].first_seq == 3);
	rr_meta_free(&m);

	/* A stop drops a detach that waits: its files stay for the replay or the next cut. */
	e = kept_commit(7, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	cut.floors[0] = 3;
	cut.floors[1] = 3;
	cut.first_seq = 4;
	e = detach_entry(8, &cut);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_detach_pending(a));
#ifdef RR_TEST_HOOKS
	atomic_store(&writer_fails, 1u);
	rr_apply_writers_stop(a);
	CHECK(detach_count == 2);
#else
	rr_apply_writers_stop(a);
#endif
	CHECK(!rr_apply_detach_pending(a));
	rr_apply_destroy(a);
	clean();
	return 0;
}

#ifdef RR_TEST_HOOKS
static _Atomic bool gate_hold;
static _Atomic uint32_t gate_runs;

/* Writer thread: counts the runs, and keeps one from being written while gate_hold is set. */
static rr_status_t writer_gate(void *ctx)
{
	RR_UNUSED(ctx);
	atomic_fetch_add(&gate_runs, 1u);

	while (atomic_load(&gate_hold)) {
		rr_clock_sleep_ms(1);
	}

	return RR_OK;
}

static rr_apply_t *abandon_apply;

/* As the server does for a checkpoint begun before the entry: the detach abandons it. */
static rr_status_t abandoning_detach(void *ctx, const rr_topic_def_t *def, uint32_t part,
                                     uint64_t floor, uint64_t index)
{
	rr_apply_checkpoint_abandon(abandon_apply);
	return fake_detach(ctx, def, part, floor, index);
}

static bool gate_reached(uint32_t runs)
{
	for (int i = 0; i < 10000 && atomic_load(&gate_runs) < runs; i++) {
		rr_clock_sleep_ms(1);
	}

	return atomic_load(&gate_runs) == runs;
}
#endif

/*
 * A detach that abandons the pending checkpoint from inside its poll, in the batch of reports that
 * holds the last SYNC: the poll is not ready and fails nothing, and the next one finds none.
 */
static int test_checkpoint_abandoned_in_poll(void)
{
#ifdef RR_TEST_HOOKS
	rr_apply_t *a;
	rr_apply_topic_ops_t ops = {.open_topic = fake_open, .detach = abandoning_detach, .ctx = NULL};
	rr_apply_writers_config_t wc = {.count = 1, .now = writer_now, .test_fail = writer_gate};
	rr_topic_def_t d = make_def(1, 2, "orders");
	rr_txlog_entry_t e = topic_entry(1, &d);
	uint64_t index = 0;
	bool ready = true;

	CHECK(new_apply(&a, 0) == 0);
	rr_apply_set_topic_ops(a, &ops);
	abandon_apply = a;
	detach_count = 0;
	fail_detach = 0;
	atomic_store(&gate_hold, false);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_writers_start(a, &wc) == RR_OK);

	for (uint64_t i = 2; i <= 4; i++) {
		e = kept_commit(i, 1);
		CHECK(rr_apply_entry(a, &e) == RR_OK);
	}

	CHECK(rr_apply_writers_drain(a) == RR_OK);

	/* The writer waits at the run of entry 5, so it reports nothing while the rest is queued. */
	atomic_store(&gate_runs, 0u);
	atomic_store(&gate_hold, true);
	e = kept_commit(5, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_checkpoint_begin(a, &index) == RR_OK && index == 5);

	rr_detach_t cut = {.topic_id = 1, .first_seq = 3, .part_count = 2, .floors = {2, 2}};

	e = detach_entry(6, &cut);
	CHECK(rr_apply_entry(a, &e) == RR_OK && detach_count == 0);
	e = kept_commit(7, 1);
	CHECK(rr_apply_entry(a, &e) == RR_OK && detach_count == 0);

	/* At the run of entry 7 the writer has reported the SYNC and the DETACH before it. */
	atomic_store(&gate_hold, false);
	CHECK(gate_reached(2));
	CHECK(rr_apply_checkpoint_poll(a, &ready) == RR_OK && !ready);
	CHECK(detach_count == 2 && detach_index == 6);
	CHECK(rr_apply_checkpoint_poll(a, &ready) == RR_ERR_INVALID && !ready);
	CHECK(rr_apply_writers_drain(a) == RR_OK);
	abandon_apply = NULL;
	rr_apply_destroy(a);
	clean();
#endif
	return 0;
}

static unsigned save_count;
static unsigned saves_at_detach; /* save_count when the detach op last ran */

static rr_status_t count_save(void *ctx, const rr_meta_t *image)
{
	RR_UNUSED(ctx);
	RR_UNUSED(image);
	save_count++;
	return RR_OK;
}

static rr_status_t saves_detach(void *ctx, const rr_topic_def_t *def, uint32_t part, uint64_t floor,
                                uint64_t index)
{
	saves_at_detach = save_count;
	return fake_detach(ctx, def, part, floor, index);
}

/*
 * A checkpoint at 5 and a DETACH at 6 on a manual store: the store saves the checkpoint before the
 * detach op deletes a file, and finish takes it after. With 3 writers the DETACH goes to writer 0
 * too, which owns no partition of the topic: its SYNC is taken before the files go.
 */
static int test_checkpoint_saved_before_detach(void)
{
	static const uint32_t counts[] = {1, 3};

	for (size_t ci = 0; ci < sizeof(counts) / sizeof(counts[0]); ci++) {
		rr_apply_t *a;
		rr_apply_topic_ops_t ops = {.open_topic = fake_open, .detach = saves_detach, .ctx = NULL};
		rr_apply_writers_config_t wc = {.count = counts[ci], .manual = true, .now = writer_now};
		rr_apply_store_config_t sc = {.manual = true, .save = count_save};
		rr_topic_def_t d = make_def(1, 2, "orders");
		rr_txlog_entry_t e = topic_entry(1, &d);
		uint64_t index = 0;
		bool ready = false;
		rr_meta_t m;

		CHECK(new_apply(&a, 0) == 0);
		rr_apply_set_topic_ops(a, &ops);
		detach_count = 0;
		fail_detach = 0;
		save_count = 0;
		saves_at_detach = 0;
		CHECK(rr_apply_entry(a, &e) == RR_OK);
		CHECK(rr_apply_writers_start(a, &wc) == RR_OK);
		CHECK(rr_apply_store_start(a, &sc) == RR_OK);

		for (uint64_t i = 2; i <= 5; i++) {
			e = kept_commit(i, 1);
			CHECK(rr_apply_entry(a, &e) == RR_OK);
		}

		CHECK(rr_apply_checkpoint_begin(a, &index) == RR_OK && index == 5);

		/* Partition 0 alone: with 3 writers its owner is writer 1. */
		rr_detach_t cut = {.topic_id = 1, .first_seq = 3, .part_count = 2, .floors = {2, 0}};

		e = detach_entry(6, &cut);
		CHECK(rr_apply_entry(a, &e) == RR_OK);
		e = kept_commit(7, 1);
		CHECK(rr_apply_entry(a, &e) == RR_OK);
		CHECK(rr_apply_store_drain(a) == RR_OK);
		CHECK(detach_count == 1 && detach_index == 6 && saves_at_detach == 1);
		CHECK(rr_apply_checkpoint_poll(a, &ready) == RR_OK && ready);
		rr_meta_init(&m, GROUP);
		CHECK(rr_apply_checkpoint_finish(a, &m) == RR_OK && m.applied_index == 5);
		CHECK(save_count == 1);
		rr_meta_free(&m);
		rr_apply_destroy(a);
		clean();
	}

	return 0;
}

/*
 * A drop does not wait for the writers: drop_files runs once the last writer of the topic passed
 * the entry, after the rolls of its queued runs are taken without the topic. A DETACH of the topic
 * that waits is dropped with it. A stop drops a drop that a stalled writer holds.
 */
static int test_writers_drop_waits(void)
{
	rr_apply_t *a;
	rr_apply_topic_ops_t ops = {.open_topic = fake_open,
	                            .roll = fake_roll,
	                            .detach = fake_detach,
	                            .drop = fake_drop,
	                            .drop_files = fake_drop_files,
	                            .ctx = NULL};
	rr_topic_def_t d = make_def(1, 2, "orders");
	rr_mem_stats_t before;
	rr_mem_stats_t after;
	rr_mem_stats_t seg_before;
	rr_mem_stats_t seg_after;

	rr_mem_get_stats(RR_MEM_TXN, &before);
	rr_mem_get_stats(RR_MEM_SEGMENT, &seg_before);
	d.segment_bytes = 1;
	CHECK(new_apply(&a, 0) == 0);
	rr_apply_set_topic_ops(a, &ops);
	drop_count = 0;
	drop_files_count = 0;
	detach_count = 0;
	roll_calls = 0;
	fail_drop = 0;
	fail_roll = 0;

	rr_txlog_entry_t e = topic_entry(1, &d);

	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(start_manual(a) == RR_OK);

	for (uint64_t i = 2; i <= 5; i++) {
		e = kept_commit(i, 1);
		CHECK(rr_apply_entry(a, &e) == RR_OK);
	}

	rr_detach_t cut = {.topic_id = 1, .first_seq = 3, .part_count = 2, .floors = {2, 2}};

	e = detach_entry(6, &cut);
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_detach_pending(a));
	e = drop_entry(7, 1, "orders");
	CHECK(rr_apply_entry(a, &e) == RR_OK && rr_apply_topic_count(a) == 0);
	CHECK(drop_count == 1 && drop_index == 7 && drop_files_count == 0);
	CHECK(rr_apply_written_index(a) == 1 && !rr_apply_detach_pending(a) && roll_calls == 0);

#ifdef RR_TEST_HOOKS
	/* One writer stalls on its first run; the other passes the drop. */
	atomic_store(&writer_fails, 1u);
	CHECK(rr_apply_writers_drain(a) == RR_ERR_NOSPACE && drop_files_count == 0);
	atomic_fetch_add(&writer_clock_us, (uint64_t) RR_APPLY_WRITER_RETRY_MS * 1000u);
#endif

	CHECK(rr_apply_writers_drain(a) == RR_OK && rr_apply_written_index(a) == 7);
	CHECK(drop_files_count == 1 && drop_files_index == 7 && detach_count == 0 && roll_calls > 0);

	/* A writer that stalls before the drop holds it: the stop forgets it, the files stay. */
	rr_topic_def_t d2 = make_def(2, 2, "refunds");

	e = topic_entry(8, &d2);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	e = kept_commit(9, 2);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	e = drop_entry(10, 2, "refunds");
	CHECK(rr_apply_entry(a, &e) == RR_OK && drop_count == 2 && drop_files_count == 1);
#ifdef RR_TEST_HOOKS
	atomic_store(&writer_fails, 1000u);
	rr_apply_writers_stop(a);
	CHECK(drop_files_count == 1);
	atomic_store(&writer_fails, 0u);
#else
	rr_apply_writers_stop(a);
	CHECK(drop_files_count == 2);
#endif
	rr_apply_destroy(a);
	clean();
	rr_mem_get_stats(RR_MEM_TXN, &after);
	rr_mem_get_stats(RR_MEM_SEGMENT, &seg_after);
	CHECK(after.used_bytes == before.used_bytes && seg_after.used_bytes == seg_before.used_bytes);
	return 0;
}

int main(void)
{
	if (test_members_follow_config() != 0 || test_founding_list() != 0 || test_group_set() != 0 ||
	    test_groups() != 0 || test_default_group_row() != 0 || test_ext_hook() != 0 ||
	    test_ext_failed() != 0 || test_ext_restore() != 0 || test_ext() != 0 ||
	    test_ext_follow() != 0 || test_ext_bad_payload() != 0 || test_ext_check() != 0 ||
	    test_ext_file() != 0 || test_ext_file_edges() != 0 || test_alter() != 0 ||
	    test_attach() != 0 || test_definitions_only() != 0 || test_alter_bad_payload() != 0 ||
	    test_alter_segment_bytes() != 0 || test_attach_segment_bytes() != 0 ||
	    test_create_and_commit() != 0 || test_duplicates() != 0 || test_duplicate_ids() != 0 ||
	    test_window_follows_detach() != 0 || test_id_mark() != 0 ||
	    test_checkpoint_keeps_config() != 0 || test_apply_again_after_crash() != 0 ||
	    test_failures() != 0 || test_roll() != 0 || test_ids_per_partition() != 0 ||
	    test_idle_partitions_cost_nothing() != 0 || test_checkpoint_active_bytes() != 0 ||
	    test_roll_failure() != 0 || test_detach() != 0 || test_drop() != 0 ||
	    test_drop_then_commit() != 0 || test_drop_delete_fails() != 0 ||
	    test_seal_job_window() != 0 || test_seal_start_fails() != 0 ||
	    test_seal_job_straddler_below() != 0 || test_seal_waiting_files() != 0 ||
	    test_seal_job_outlives_topic() != 0 || test_writers_add_queued() != 0 ||
	    test_writers_ext_queued() != 0 || test_writers_detach_waits() != 0 ||
	    test_writers_drop_waits() != 0 || test_checkpoint_abandoned_in_poll() != 0 ||
	    test_checkpoint_saved_before_detach() != 0) {
		clean();
		return 1;
	}

	clean();
	return 0;
}
