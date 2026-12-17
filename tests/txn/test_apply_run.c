/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/core/limits.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/hdrblock.h"
#include "ratchet/format/partition.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/format/txn_payload.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/segment.h"
#include "ratchet/txn/apply.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR_NAME "test_apply_run.d"
#define GROUP 3u
#define TOPIC 1u
#define PARTS_MAX 64u
#define FILES_MAX 64u
#define MSGS_MAX 4096u
#define KB 1024u
#define MB (1024u * 1024u)

/* The files of one writer: the apply's, or the reference that writes as the apply did before. */
typedef struct side {
	const char *prefix;
	rr_segment_t *seg[PARTS_MAX];
	uint64_t bases[PARTS_MAX][FILES_MAX];
	uint32_t files[PARTS_MAX];
} side_t;

static uint8_t segment_buf[RR_SEGMENT_BUF_BYTES];
static uint8_t ref_buf[RR_SEGMENT_BUF_BYTES];
static const uint8_t kek[RR_KEY_BYTES] = {7, 1, 7, 2, 7, 3, 7, 4, 7, 5, 7, 6, 7, 7, 7, 8,
                                          7, 9, 7, 1, 7, 2, 7, 3, 7, 4, 7, 5, 7, 6, 7, 7};
static side_t app = {.prefix = "a"};
static side_t ref = {.prefix = "r"};
static int encrypted;
static uint32_t app_block_bytes; /* the block size of the apply's files, 0 for the default */
static int fail_roll_part = -1;  /* the partition whose roll fails, -1 for none */

static uint8_t *payload;
static uint8_t *values;
static uint8_t hdr[64];
static size_t hdr_len;
static rr_txn_msg_t msgs[MSGS_MAX];
static rr_message_view_t views[MSGS_MAX];
static uint8_t cmp_a[64 * KB];
static uint8_t cmp_b[64 * KB];

static rr_status_t unlink_visit(const char *name, void *ctx)
{
	char path[256];

	RR_UNUSED(ctx);
	snprintf(path, sizeof(path), "%s/%s", DIR_NAME, name);
	remove(path);
	return RR_OK;
}

static void close_side(side_t *s)
{
	for (uint32_t p = 0; p < PARTS_MAX; p++) {
		if (s->seg[p] != NULL) {
			rr_segment_close(s->seg[p]);
		}

		s->seg[p] = NULL;
		s->files[p] = 0;
	}
}

static void clean(void)
{
	close_side(&app);
	close_side(&ref);

	if (rr_dir_list(DIR_NAME, unlink_visit, NULL) == RR_OK) {
		rr_dir_remove(DIR_NAME);
	}
}

static void file_path(const side_t *s, uint32_t part, uint64_t base, char *out, size_t cap)
{
	snprintf(out, cap, "%s/%s-p%u-%llu.prt", DIR_NAME, s->prefix, (unsigned) part,
	         (unsigned long long) base);
}

static rr_status_t make_file(side_t *s, uint32_t part, uint64_t base, uint32_t block_bytes,
                             rr_segment_t **out)
{
	char path[128];
	rr_segment_config_t cfg = {0};

	if (s->files[part] == FILES_MAX) {
		return RR_ERR_LIMIT;
	}

	file_path(s, part, base, path, sizeof(path));
	cfg.path = path;
	cfg.group_id = GROUP;
	cfg.segment_id = part;
	cfg.base_offset = base;
	cfg.partition_map_version = 1;
	cfg.topic_id = TOPIC;
	cfg.block_bytes = block_bytes;
	cfg.kek = encrypted ? kek : NULL;

	rr_status_t st = rr_segment_create(&cfg, out);

	if (st == RR_OK) {
		s->bases[part][s->files[part]++] = base;
	}

	return st;
}

static rr_status_t op_open(void *ctx, const rr_topic_def_t *def, const uint64_t *synced_next,
                           rr_segment_t **segments)
{
	RR_UNUSED(ctx);
	RR_UNUSED(synced_next);

	for (uint32_t p = 0; p < def->partition_count; p++) {
		rr_status_t st = make_file(&app, p, 0, app_block_bytes, &app.seg[p]);

		if (st != RR_OK) {
			return st;
		}

		segments[p] = app.seg[p];
	}

	return RR_OK;
}

/* The server's contract: sync the old file and make the next one. The apply closes the old one. */
static rr_status_t op_roll(void *ctx, const rr_topic_def_t *def, uint32_t part, rr_segment_t *old,
                           rr_segment_t **fresh)
{
	RR_UNUSED(ctx);
	RR_UNUSED(def);

	if ((int) part == fail_roll_part || rr_segment_sync(old) != RR_OK) {
		return RR_ERR_IO;
	}

	rr_status_t st = make_file(&app, part, rr_segment_next_offset(old), app_block_bytes, fresh);

	if (st == RR_OK) {
		app.seg[part] = *fresh;
	}

	return st;
}

static rr_topic_def_t make_def(uint32_t parts, uint64_t segment_bytes)
{
	rr_topic_def_t d;

	memset(&d, 0, sizeof(d));
	d.topic_id = TOPIC;
	d.group_id = RR_GROUP_DEFAULT_ID;
	d.partition_count = parts;
	d.max_message_bytes = RR_MESSAGE_HARD_MAX_BYTES;
	d.segment_bytes = segment_bytes;
	d.encrypted = (uint8_t) encrypted;
	snprintf(d.name, sizeof(d.name), "runs");
	return d;
}

static uint8_t topic_pay[RR_TOPIC_CREATE_MAX_BYTES];

static int create_topic(rr_apply_t *a, const rr_topic_def_t *d)
{
	size_t len = 0;
	rr_txlog_entry_t e = {0};

	CHECK(rr_topic_create_encode(d, "", topic_pay, &len) == RR_OK);
	e.index = 1;
	e.term = 1;
	e.kind = RR_TXLOG_TOPIC_CREATE;
	e.group_id = GROUP;
	e.payload = topic_pay;
	e.payload_len = (uint32_t) len;
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	return 0;
}

static int new_apply(rr_apply_t **a, uint64_t applied)
{
	rr_apply_topic_ops_t ops = {.open_topic = op_open, .roll = op_roll, .ctx = NULL};

	CHECK(rr_apply_create(applied, segment_buf, a) == RR_OK);
	rr_apply_set_topic_ops(*a, &ops);
	return 0;
}

static int setup(int enc)
{
	clean();
	encrypted = enc;
	app_block_bytes = 0;
	fail_roll_part = -1;
	CHECK(rr_dir_create(DIR_NAME) == RR_OK);
	return 0;
}

static void message_key(uint64_t key, uint8_t id[RR_IDEM_KEY_BYTES])
{
	memset(id, 0xa5, RR_IDEM_KEY_BYTES);

	for (unsigned i = 0; i < 8; i++) {
		id[i] = (uint8_t) (key >> (8u * i));
	}
}

/*
 * Commit entry number n of count messages of about size bytes. Every third message has no key,
 * every fifth one has a header, and the sizes vary so blocks fill at different points.
 */
static int make_entry(uint64_t n, uint32_t count, uint32_t size, rr_txlog_entry_t *e)
{
	CHECK(count <= MSGS_MAX);
	memset(msgs, 0, count * sizeof(msgs[0]));

	for (uint32_t i = 0; i < count; i++) {
		uint64_t key = n * MSGS_MAX + i + 1;
		uint32_t key_len = key % 3 == 0 ? 0u : 8u;
		uint32_t trim = (uint32_t) (key % 61u) + key_len;

		msgs[i].topic_id = TOPIC;
		message_key(key, msgs[i].rec.idem_key);
		msgs[i].rec.payload_tag = (uint32_t) (key % 4u);
		msgs[i].rec.key = key_len != 0 ? values + (key % 251u) : NULL;
		msgs[i].rec.key_len = key_len;
		msgs[i].rec.value = values + (key % 13u);
		msgs[i].rec.value_len = size - trim;

		if (key % 5 == 0) {
			msgs[i].rec.hdr_block = hdr;
			msgs[i].rec.hdr_block_len = (uint32_t) hdr_len;
		}
	}

	rr_txn_payload_t p = {1, n, 1000u * n, msgs, count};
	size_t len = 0;

	CHECK(rr_txn_payload_encode(&p, payload, RR_TXN_ENTRY_MAX_BYTES, &len) == RR_OK);
	memset(e, 0, sizeof(*e));
	e->index = n;
	e->term = 1;
	e->kind = RR_TXLOG_COMMIT;
	e->group_id = GROUP;
	e->payload = payload;
	e->payload_len = (uint32_t) len;
	return 0;
}

/* Fill views with the messages of the last entry made that land in partition p. */
static size_t fill_views(uint32_t parts, uint32_t p, uint64_t commit_ts, uint32_t count,
                         uint64_t first_seq)
{
	size_t n = 0;

	for (uint32_t i = 0; i < count; i++) {
		if (rr_partition_for(msgs[i].rec.idem_key, parts) != p) {
			continue;
		}

		rr_message_view_t *v = &views[n++];

		v->topic_seq = first_seq + i;
		v->commit_ts_us = commit_ts;
		v->payload_tag = msgs[i].rec.payload_tag;
		memcpy(v->idem_key, msgs[i].rec.idem_key, RR_IDEM_KEY_BYTES);
		v->hdr_block = msgs[i].rec.hdr_block;
		v->hdr_block_len = msgs[i].rec.hdr_block_len;
		v->key = msgs[i].rec.key;
		v->key_len = msgs[i].rec.key_len;
		v->value = msgs[i].rec.value;
		v->value_len = msgs[i].rec.value_len;
	}

	return n;
}

/* Write the messages of the last entry made the way the apply did before runs: real sizes. */
static int ref_write(uint32_t parts, uint64_t segment_bytes, uint64_t commit_ts, uint32_t count,
                     uint64_t *seq)
{
	uint64_t first_seq = *seq;

	for (uint32_t p = 0; p < parts; p++) {
		size_t n = fill_views(parts, p, commit_ts, count, first_seq);

		if (n == 0) {
			continue;
		}

		rr_segment_t *seg = ref.seg[p];

		if (rr_segment_size_bytes(seg) >= segment_bytes &&
		    rr_segment_next_offset(seg) != rr_segment_base_offset(seg)) {
			uint64_t base = rr_segment_next_offset(seg);

			rr_segment_close(seg);
			ref.seg[p] = NULL;
			CHECK(make_file(&ref, p, base, 0, &ref.seg[p]) == RR_OK);
		}

		rr_offset_t last;

		CHECK(rr_segment_append_batch(ref.seg[p], ref_buf, views, n, &last) == RR_OK);
	}

	*seq = first_seq + count;
	return 0;
}

static int same_file(uint32_t part, uint64_t base)
{
	char pa[128];
	char pb[128];
	rr_file_t fa;
	rr_file_t fb;
	uint64_t size_a = 0;
	uint64_t size_b = 0;

	file_path(&app, part, base, pa, sizeof(pa));
	file_path(&ref, part, base, pb, sizeof(pb));
	CHECK(rr_file_open(pa, RR_FILE_READ, &fa) == RR_OK);
	CHECK(rr_file_open(pb, RR_FILE_READ, &fb) == RR_OK);

	int same = rr_file_size(&fa, &size_a) == RR_OK && rr_file_size(&fb, &size_b) == RR_OK &&
	           size_a == size_b && size_a > 0;

	for (uint64_t off = 0; same && !encrypted && off < size_a; off += sizeof(cmp_a)) {
		size_t na = 0;
		size_t nb = 0;

		same = rr_file_pread(&fa, cmp_a, sizeof(cmp_a), off, &na) == RR_OK &&
		       rr_file_pread(&fb, cmp_b, sizeof(cmp_b), off, &nb) == RR_OK && na == nb &&
		       memcmp(cmp_a, cmp_b, na) == 0;
	}

	rr_file_close(&fa);
	rr_file_close(&fb);
	CHECK(same);
	return 0;
}

/* The same files at the same bases, byte for byte (same sizes when encrypted: keys are random). */
static int same_files(uint32_t parts, uint32_t *rolls)
{
	*rolls = 0;

	for (uint32_t p = 0; p < parts; p++) {
		CHECK(app.files[p] == ref.files[p]);

		for (uint32_t f = 0; f < app.files[p]; f++) {
			CHECK(app.bases[p][f] == ref.bases[p][f]);
			CHECK(same_file(p, app.bases[p][f]) == 0);
		}

		*rolls += app.files[p] - 1;
	}

	return 0;
}

/*
 * Entries of count messages of about size bytes, through the apply and through the reference, with
 * files of topic_bytes / parts. Then a second apply over the same files applies them again, which
 * writes nothing, and two more.
 */
static int run_case(uint32_t parts, uint32_t size, uint32_t count, uint32_t entries,
                    uint64_t topic_bytes, int enc)
{
	uint64_t segment_bytes = topic_bytes / parts;

	rr_apply_t *a;
	rr_txlog_entry_t e;
	uint64_t seq = 1;
	uint32_t rolls = 0;

	CHECK(setup(enc) == 0);
	CHECK(new_apply(&a, 0) == 0);

	rr_topic_def_t d = make_def(parts, segment_bytes);

	CHECK(create_topic(a, &d) == 0);

	for (uint32_t p = 0; p < parts; p++) {
		CHECK(make_file(&ref, p, 0, 0, &ref.seg[p]) == RR_OK);
	}

	for (uint64_t n = 2; n < 2u + entries; n++) {
		CHECK(make_entry(n, count, size, &e) == 0);
		CHECK(rr_apply_entry(a, &e) == RR_OK);
		CHECK(ref_write(parts, segment_bytes, 1000u * n, count, &seq) == 0);
		CHECK(atomic_load(rr_apply_topic_visible(a, TOPIC)) == seq);
	}

	CHECK(same_files(parts, &rolls) == 0);
	CHECK(rolls > 0);
	rr_apply_destroy(a);

	rr_apply_t *b;
	rr_apply_topic_t t = {
	    .topic_id = TOPIC, .partition_count = parts, .segments = app.seg, .next_seq = 1, .def = &d};
	uint32_t again = 0;

	CHECK(new_apply(&b, 1) == 0);
	CHECK(rr_apply_add_topic(b, &t) == RR_OK);

	for (uint64_t n = 2; n < 2u + entries; n++) {
		CHECK(make_entry(n, count, size, &e) == 0);
		CHECK(rr_apply_entry(b, &e) == RR_OK);
	}

	CHECK(same_files(parts, &again) == 0 && again == rolls);

	for (uint64_t n = 2u + entries; n < 4u + entries; n++) {
		CHECK(make_entry(n, count, size, &e) == 0);
		CHECK(rr_apply_entry(b, &e) == RR_OK);
		CHECK(ref_write(parts, segment_bytes, 1000u * n, count, &seq) == 0);
	}

	CHECK(same_files(parts, &again) == 0);
	CHECK(atomic_load(rr_apply_topic_visible(b, TOPIC)) == seq);
	rr_apply_destroy(b);
	clean();
	return 0;
}

static int test_same_files(void)
{
	static const uint32_t parts[] = {1, 4, PARTS_MAX};

	for (int enc = 0; enc <= 1; enc++) {
		for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
			CHECK(run_case(parts[i], KB, 2500, 5, 3u * MB, enc) == 0);
			CHECK(run_case(parts[i], MB, 6, 6, 5u * MB, enc) == 0);
			CHECK(run_case(parts[i], RR_MESSAGE_HARD_MAX_BYTES, 7, 3, 12u * MB, enc) == 0);
		}
	}

	return 0;
}

/* A key whose message lands in partition part of parts, from start on. */
static uint64_t key_for(uint32_t part, uint32_t parts, uint64_t start)
{
	uint8_t id[RR_IDEM_KEY_BYTES];

	for (uint64_t k = start;; k++) {
		message_key(k, id);

		if (rr_partition_for(id, parts) == part) {
			return k;
		}
	}
}

/* An entry with one message in each of partitions 0 and 1. */
static int two_part_entry(uint64_t n, rr_txlog_entry_t *e)
{
	static const uint8_t value[4] = {1, 2, 3, 4};

	memset(msgs, 0, 2 * sizeof(msgs[0]));

	for (uint32_t p = 0; p < 2; p++) {
		msgs[p].topic_id = TOPIC;
		message_key(key_for(p, 2, n * 1000u), msgs[p].rec.idem_key);
		msgs[p].rec.value = value;
		msgs[p].rec.value_len = sizeof(value);
	}

	rr_txn_payload_t pl = {1, n, 1000u * n, msgs, 2};
	size_t len = 0;

	CHECK(rr_txn_payload_encode(&pl, payload, RR_TXN_ENTRY_MAX_BYTES, &len) == RR_OK);
	memset(e, 0, sizeof(*e));
	e->index = n;
	e->term = 1;
	e->kind = RR_TXLOG_COMMIT;
	e->group_id = GROUP;
	e->payload = payload;
	e->payload_len = (uint32_t) len;
	return 0;
}

/* A topic becomes visible only when every run of the entry is written, not after the first. */
static int test_visible_waits_for_every_run(void)
{
	rr_apply_t *a;
	rr_txlog_entry_t e;

	CHECK(setup(0) == 0);
	CHECK(new_apply(&a, 0) == 0);

	rr_topic_def_t d = make_def(2, 1);

	CHECK(create_topic(a, &d) == 0);
	CHECK(two_part_entry(2, &e) == 0);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(atomic_load(rr_apply_topic_visible(a, TOPIC)) == 3);

	fail_roll_part = 1;
	CHECK(two_part_entry(3, &e) == 0);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_IO);
	CHECK(app.files[0] == 2 && app.files[1] == 1);
	CHECK(rr_segment_next_offset(app.seg[0]) == 2 && rr_segment_next_offset(app.seg[1]) == 1);
	CHECK(atomic_load(rr_apply_topic_visible(a, TOPIC)) == 3);

	rr_apply_destroy(a);
	clean();
	return 0;
}

/* A file whose size is not the one the apply projected stops the apply. */
static int test_size_mismatch_stops_the_apply(void)
{
	rr_apply_t *a;
	rr_txlog_entry_t e;

	CHECK(setup(0) == 0);
	app_block_bytes = RR_SEGMENT_BLOCK_MIN_BYTES;
	CHECK(new_apply(&a, 0) == 0);

	rr_topic_def_t d = make_def(1, 1ull << 30);

	CHECK(create_topic(a, &d) == 0);
	CHECK(make_entry(2, 64, KB, &e) == 0);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_CORRUPT);
	CHECK(atomic_load(rr_apply_topic_visible(a, TOPIC)) == 1);

	rr_apply_destroy(a);
	clean();
	return 0;
}

/*
 * A crash in the middle of a run left its first messages in the file: the apply over the reopened
 * file writes the rest, and projects only the rest.
 */
static int test_replay_mid_run(void)
{
	rr_apply_t *a;
	rr_txlog_entry_t e;
	rr_offset_t last;

	CHECK(setup(0) == 0);
	CHECK(new_apply(&a, 0) == 0);

	rr_topic_def_t d = make_def(1, 1ull << 30);

	CHECK(create_topic(a, &d) == 0);
	rr_apply_destroy(a);
	CHECK(make_entry(2, 100, KB, &e) == 0);
	CHECK(fill_views(1, 0, 2000u, 100, 1) == 100);
	CHECK(rr_segment_append_batch(app.seg[0], ref_buf, views, 40, &last) == RR_OK && last == 39);

	rr_apply_topic_t t = {
	    .topic_id = TOPIC, .partition_count = 1, .segments = app.seg, .next_seq = 1, .def = &d};

	CHECK(new_apply(&a, 1) == 0);
	CHECK(rr_apply_add_topic(a, &t) == RR_OK);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_segment_next_offset(app.seg[0]) == 100);
	CHECK(atomic_load(rr_apply_topic_visible(a, TOPIC)) == 101);

	rr_apply_destroy(a);
	clean();
	return 0;
}

int main(void)
{
	rr_header_t h = {
	    .name = "trace", .name_len = 5, .value = (const uint8_t *) "abc123", .value_len = 6};

	payload = rr_alloc(RR_MEM_TXN, RR_TXN_ENTRY_MAX_BYTES);
	values = rr_alloc(RR_MEM_TXN, RR_MESSAGE_HARD_MAX_BYTES + 256u);
	CHECK(payload != NULL && values != NULL);
	CHECK(rr_hdrblock_encode(&h, 1, hdr, sizeof(hdr), &hdr_len) == RR_OK);

	for (size_t i = 0; i < RR_MESSAGE_HARD_MAX_BYTES + 256u; i++) {
		values[i] = (uint8_t) (i * 131u + 17u);
	}

	int failed = 0;

	failed |= test_same_files();
	failed |= test_replay_mid_run();
	failed |= test_visible_waits_for_every_run();
	failed |= test_size_mismatch_stops_the_apply();

	rr_free(payload);
	rr_free(values);
	clean();

	if (failed == 0) {
		printf("apply_run: all passed\n");
	}

	return failed;
}
