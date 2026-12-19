/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/limits.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/drop_payload.h"
#include "ratchet/format/hdrblock.h"
#include "ratchet/format/principal_hash.h"
#include "ratchet/format/record.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/format/txn_payload.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/metafile.h"
#include "ratchet/storage/segment.h"
#include "ratchet/storage/segment_files.h"
#include "ratchet/storage/storage_test.h"
#include "ratchet/storage/topic_reader.h"
#include "ratchet/txn/apply.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR_NAME "test_apply_writers.d"
#define GROUP 3u
#define TOPIC 1u
#define PARTS_MAX 64u
#define FILES_MAX 256u
#define MSGS_MAX 40000u
#define ENTRIES_MAX 64u
#define JOBS_MAX 4096u
#define KB 1024u
#define MB (1024u * 1024u)

/* A sealed file whose index job never ends: later files of its partition wait behind it. */
typedef struct job {
	rr_segment_t *old;
	rr_idset_t *ids;
} job_t;

/* The files of one apply: the reference writes inline (writers 0), the other one on writers. */
typedef struct side {
	const char *dir;
	rr_segment_t *seg[PARTS_MAX];
	uint64_t bases[PARTS_MAX][FILES_MAX];
	uint32_t files[PARTS_MAX];
	int fail_roll_part; /* the partition whose roll fails, -1 for none */
	job_t jobs[JOBS_MAX];
	uint32_t job_count;
} side_t;

static uint8_t ref_buf[RR_SEGMENT_BUF_BYTES];
static uint8_t app_buf[RR_SEGMENT_BUF_BYTES];
static const uint8_t kek[RR_KEY_BYTES] = {7, 1, 7, 2, 7, 3, 7, 4, 7, 5, 7, 6, 7, 7, 7, 8,
                                          7, 9, 7, 1, 7, 2, 7, 3, 7, 4, 7, 5, 7, 6, 7, 7};
static side_t ref = {.dir = DIR_NAME "/r"};
static side_t app = {.dir = DIR_NAME "/a"};
static int encrypted;
static int stall_seals;

static uint8_t *values;
static uint8_t *scratch; /* RR_TXN_ENTRY_MAX_BYTES, to encode an entry */
static uint8_t hdr[64];
static size_t hdr_len;
static rr_txn_msg_t msgs[MSGS_MAX];
static uint8_t cmp_a[64 * KB];
static uint8_t cmp_b[64 * KB];

/* Payloads that a queued run may still read, freed once the written index passes them. */
static uint8_t *kept[ENTRIES_MAX];
static uint64_t kept_index[ENTRIES_MAX];

/* PREPARE payloads by log index, for read_prepare. */
static uint8_t *prepared[ENTRIES_MAX];
static size_t prepared_len[ENTRIES_MAX];

static _Atomic uint64_t wakes;

/* The writers' clock, moved by hand, and the runs of the writers' side that fail before a write. */
static _Atomic uint64_t clock_us = 1;
#ifdef RR_TEST_HOOKS
static _Atomic uint32_t fail_runs;
static _Atomic int fail_st;
#endif

static rr_status_t rm_visit(const char *name, void *ctx);

static void rm_tree(const char *path)
{
	char own[512];

	snprintf(own, sizeof(own), "%s", path);

	if (rr_dir_list(own, rm_visit, own) == RR_OK) {
		rr_dir_remove(path);
	} else {
		remove(path);
	}
}

static rr_status_t rm_visit(const char *name, void *ctx)
{
	char path[512];

	snprintf(path, sizeof(path), "%s/%s", (const char *) ctx, name);
	rm_tree(path);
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

	for (uint32_t i = 0; i < s->job_count; i++) {
		rr_segment_close(s->jobs[i].old);
		rr_idset_destroy(s->jobs[i].ids);
	}

	s->job_count = 0;
	s->fail_roll_part = -1;
}

static void free_kept(void)
{
	for (uint32_t i = 0; i < ENTRIES_MAX; i++) {
		rr_free(kept[i]);
		kept[i] = NULL;
		rr_free(prepared[i]);
		prepared[i] = NULL;
		prepared_len[i] = 0;
	}
}

static void clean(void)
{
	close_side(&ref);
	close_side(&app);
	free_kept();
	rm_tree(DIR_NAME);
	encrypted = 0;
	stall_seals = 0;
}

static rr_status_t make_file(side_t *s, uint32_t part, uint64_t base, rr_segment_t **out)
{
	char pdir[256];
	char path[256];
	rr_segment_config_t cfg = {0};

	if (s->files[part] == FILES_MAX) {
		return RR_ERR_LIMIT;
	}

	rr_status_t st = rr_segment_part_dir(s->dir, part, pdir, sizeof(pdir));

	if (st == RR_OK) {
		st = rr_dir_create_all(pdir);
	}

	if (st == RR_OK) {
		st = rr_segment_file_path(s->dir, part, base, path, sizeof(path));
	}

	if (st != RR_OK) {
		return st;
	}

	cfg.path = path;
	cfg.group_id = GROUP;
	cfg.segment_id = part;
	cfg.base_offset = base;
	cfg.partition_map_version = 1;
	cfg.topic_id = TOPIC;
	cfg.kek = encrypted ? kek : NULL;
	st = rr_segment_create(&cfg, out);

	if (st == RR_OK) {
		s->bases[part][s->files[part]++] = base;
	}

	return st;
}

static rr_status_t op_open(void *ctx, const rr_topic_def_t *def, const uint64_t *synced_next,
                           rr_segment_t **segments)
{
	side_t *s = ctx;

	RR_UNUSED(synced_next);

	for (uint32_t p = 0; p < def->partition_count; p++) {
		rr_status_t st = make_file(s, p, 0, &s->seg[p]);

		if (st != RR_OK) {
			return st;
		}

		segments[p] = s->seg[p];
	}

	return RR_OK;
}

/* Runs on the writer thread of the partition when the apply has writers. */
static rr_status_t op_roll(void *ctx, const rr_topic_def_t *def, uint32_t part, rr_segment_t *old,
                           rr_segment_t **fresh)
{
	side_t *s = ctx;

	RR_UNUSED(def);

	if ((int) part == s->fail_roll_part || rr_segment_sync(old) != RR_OK) {
		return RR_ERR_IO;
	}

	rr_status_t st = make_file(s, part, rr_segment_next_offset(old), fresh);

	if (st == RR_OK) {
		s->seg[part] = *fresh;
	}

	return st;
}

static rr_status_t op_start_seal(void *ctx, const rr_topic_def_t *def, uint32_t part,
                                 rr_segment_t *old, uint64_t base_offset, uint64_t below,
                                 rr_idset_t *ids)
{
	side_t *s = ctx;

	RR_UNUSED(def);
	RR_UNUSED(part);
	RR_UNUSED(base_offset);
	RR_UNUSED(below);

	if (s->job_count == JOBS_MAX) {
		return RR_ERR_LIMIT;
	}

	s->jobs[s->job_count++] = (job_t) {old, ids};
	return RR_OK;
}

static rr_status_t read_prepare(void *ctx, uint64_t index, uint8_t *out, size_t len)
{
	RR_UNUSED(ctx);

	if (index >= ENTRIES_MAX || prepared[index] == NULL || prepared_len[index] != len) {
		return RR_ERR_NOT_FOUND;
	}

	memcpy(out, prepared[index], len);
	return RR_OK;
}

static void on_wake(void *ctx)
{
	RR_UNUSED(ctx);
	atomic_fetch_add(&wakes, 1u);
}

static rr_status_t test_now(uint64_t *us)
{
	*us = atomic_load(&clock_us);
	return RR_OK;
}

#ifdef RR_TEST_HOOKS
/* Any writer thread. Only the writers' side fails: the reference writes every run. */
static rr_status_t test_fail(void *ctx)
{
	uint32_t n = atomic_load(&fail_runs);

	while (ctx == &app && n != 0) {
		if (atomic_compare_exchange_weak(&fail_runs, &n, n - 1u)) {
			return (rr_status_t) atomic_load(&fail_st);
		}
	}

	return RR_OK;
}
#endif

/* The backlog of the writers that new_apply starts next; a limit of 0 gives them none. */
static _Atomic uint64_t backlog_used;
static uint64_t backlog_limit;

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

/* An apply over side s, its writers started before the topic is created. */
static int new_apply(side_t *s, uint8_t *buf, uint32_t writers, bool manual,
                     const rr_topic_def_t *d, rr_apply_t **a)
{
	rr_apply_topic_ops_t ops = {.open_topic = op_open, .roll = op_roll, .ctx = s};
	rr_apply_log_ops_t log = {read_prepare, NULL};
	rr_apply_writers_config_t wc = {
	    .count = writers, .manual = manual, .wake = on_wake, .ctx = s, .now = test_now};

#ifdef RR_TEST_HOOKS
	wc.test_fail = test_fail;
#endif

	if (backlog_limit != 0 && s == &app) {
		wc.backlog_used = &backlog_used;
		wc.backlog_limit = backlog_limit;
	}

	/* Only the writers' side stalls: the reference makes no index at all. */
	if (stall_seals && s == &app) {
		ops.start_seal = op_start_seal;
	}

	CHECK(rr_apply_create(0, buf, a) == RR_OK);
	rr_apply_set_topic_ops(*a, &ops);
	rr_apply_set_log_ops(*a, &log);
	CHECK(rr_apply_writers_start(*a, &wc) == RR_OK);

	size_t len = 0;
	rr_txlog_entry_t e = {0};

	CHECK(rr_topic_create_encode(d, "", topic_pay, &len) == RR_OK);
	e.index = 1;
	e.term = 1;
	e.kind = RR_TXLOG_TOPIC_CREATE;
	e.group_id = GROUP;
	e.payload = topic_pay;
	e.payload_len = (uint32_t) len;
	CHECK(rr_apply_entry(*a, &e) == RR_OK);
	/* The create's table item holds the written index back until a manual writer runs it. */
	CHECK(rr_apply_writers_drain(*a) == RR_OK);
	return 0;
}

static int setup(int enc, int stall)
{
	clean();
	encrypted = enc;
	stall_seals = stall;
	CHECK(rr_dir_create_all(ref.dir) == RR_OK && rr_dir_create_all(app.dir) == RR_OK);
	return 0;
}

static void message_key(uint64_t key, uint8_t id[RR_IDEM_KEY_BYTES])
{
	memset(id, 0xa5, RR_IDEM_KEY_BYTES);

	for (unsigned i = 0; i < 8; i++) {
		id[i] = (uint8_t) (key >> (8u * i));
	}
}

/* Messages n * MSGS_MAX + 1 on of about size bytes: some without a key, some with a header. */
static void make_msgs(uint64_t n, uint32_t count, uint32_t size)
{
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
		msgs[i].rec.value_len = size > trim ? size - trim : 1u;

		if (key % 5 == 0) {
			msgs[i].rec.hdr_block = hdr;
			msgs[i].rec.hdr_block_len = (uint32_t) hdr_len;
		}
	}
}

static rr_txlog_entry_t entry_of(uint64_t n, uint8_t kind, const uint8_t *payload, size_t len)
{
	rr_txlog_entry_t e = {0};

	e.index = n;
	e.term = 1;
	e.kind = kind;
	e.group_id = GROUP;
	e.payload = payload;
	e.payload_len = (uint32_t) len;
	return e;
}

/* A COMMIT entry at index n in its own buffer, kept until the written index passes it. */
static int make_commit(uint64_t n, uint32_t count, uint32_t size, rr_txlog_entry_t *e)
{
	CHECK(n < ENTRIES_MAX && count <= MSGS_MAX && kept[n] == NULL);
	make_msgs(n, count, size);

	rr_txn_payload_t p = {1, n, 1000u * n, msgs, count};
	size_t len = 0;

	CHECK(rr_txn_payload_encode(&p, scratch, RR_TXN_ENTRY_MAX_BYTES, &len) == RR_OK);
	kept[n] = rr_alloc(RR_MEM_TXN, len);
	CHECK(kept[n] != NULL);
	memcpy(kept[n], scratch, len);
	kept_index[n] = n;
	*e = entry_of(n, RR_TXLOG_COMMIT, kept[n], len);
	return 0;
}

/* Free the payloads that no queued run of a reads any more. */
static void release_written(const rr_apply_t *a)
{
	uint64_t written = rr_apply_written_index(a);

	for (uint32_t i = 0; i < ENTRIES_MAX; i++) {
		if (kept[i] != NULL && kept_index[i] <= written) {
			rr_free(kept[i]);
			kept[i] = NULL;
		}
	}
}

/* Read every message below visible that the reader has not returned yet: all must be there. */
static int read_to(rr_topic_reader_t *r, uint64_t visible, uint64_t *next)
{
	for (;;) {
		rr_topic_msg_t m;
		bool got = false;

		CHECK(rr_topic_reader_next(r, visible, &m, &got) == RR_OK);

		if (!got) {
			break;
		}

		CHECK(m.topic_seq == *next);
		(*next)++;
	}

	CHECK(*next == visible);
	return 0;
}

static int same_file(uint32_t part, uint64_t base)
{
	char pa[256];
	char pb[256];
	rr_file_t fa;
	rr_file_t fb;
	uint64_t size_a = 0;
	uint64_t size_b = 0;

	CHECK(rr_segment_file_path(app.dir, part, base, pa, sizeof(pa)) == RR_OK);
	CHECK(rr_segment_file_path(ref.dir, part, base, pb, sizeof(pb)) == RR_OK);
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
 * Apply the same entry on the reference and on the writers. Manual writers write nothing before the
 * drain, so the entry is not visible; threads are polled and the reader checks that visible never
 * runs ahead of the files.
 */
static int apply_both(rr_apply_t *r, rr_apply_t *w, bool manual, const rr_txlog_entry_t *e,
                      rr_topic_reader_t *reader, uint64_t *next)
{
	uint64_t before = atomic_load(rr_apply_topic_visible(w, TOPIC));

	CHECK(rr_apply_entry(r, e) == RR_OK);
	CHECK(rr_apply_entry(w, e) == RR_OK);

	uint64_t want = atomic_load(rr_apply_topic_visible(r, TOPIC));

	if (manual) {
		CHECK(want == before || atomic_load(rr_apply_topic_visible(w, TOPIC)) < want);
		CHECK(rr_apply_written_index(w) < e->index || want == before);
		CHECK(rr_apply_writers_drain(w) == RR_OK);
	} else {
		CHECK(rr_apply_writers_poll(w) == RR_OK);
	}

	CHECK(read_to(reader, atomic_load(rr_apply_topic_visible(w, TOPIC)), next) == 0);
	release_written(w);
	return 0;
}

/*
 * Entries of count messages of about size bytes through the reference and through writers, with
 * files of topic_bytes / parts. The files must match and roll; visible ends at the same sequence.
 */
static int run_case(uint32_t writers, bool manual, uint32_t parts, uint32_t size, uint32_t count,
                    uint32_t entries, uint64_t topic_bytes, int enc, int stall)
{
	rr_apply_t *r;
	rr_apply_t *w;
	rr_topic_reader_t *reader = NULL;
	uint64_t next = 1;
	uint32_t rolls = 0;

	CHECK(setup(enc, stall) == 0);

	rr_topic_def_t d = make_def(parts, topic_bytes / parts);

	CHECK(new_apply(&ref, ref_buf, 0, false, &d, &r) == 0);
	CHECK(new_apply(&app, app_buf, writers, manual, &d, &w) == 0);
	CHECK(rr_topic_reader_open(app.dir, parts, enc ? kek : NULL, 1, &reader) == RR_OK);

	for (uint64_t n = 2; n < 2u + entries; n++) {
		rr_txlog_entry_t e;

		CHECK(make_commit(n, count, size, &e) == 0);
		CHECK(apply_both(r, w, manual, &e, reader, &next) == 0);
	}

	CHECK(rr_apply_writers_drain(w) == RR_OK);
	CHECK(read_to(reader, atomic_load(rr_apply_topic_visible(w, TOPIC)), &next) == 0);
	CHECK(atomic_load(rr_apply_topic_visible(w, TOPIC)) ==
	      atomic_load(rr_apply_topic_visible(r, TOPIC)));
	CHECK(rr_apply_written_index(w) == 1u + entries);
	rr_topic_reader_close(reader);
	rr_apply_destroy(r);
	rr_apply_destroy(w);
	CHECK(same_files(parts, &rolls) == 0);
	CHECK(rolls > 0);
	clean();
	return 0;
}

static int test_same_files(void)
{
	static const uint32_t parts[] = {1, 4, PARTS_MAX};
	static const uint32_t writers[] = {1, 3};

	for (int enc = 0; enc <= 1; enc++) {
		for (size_t wi = 0; wi < 2; wi++) {
			for (int manual = 1; manual >= 0; manual--) {
				for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
					CHECK(run_case(writers[wi], manual != 0, parts[i], KB, 2500, 5, 3u * MB, enc,
					               0) == 0);
				}

				CHECK(run_case(writers[wi], manual != 0, 4, MB, 6, 6, 5u * MB, enc, 0) == 0);
			}
		}
	}

	return 0;
}

/*
 * The index job of a sealed file never ends on the writers' side: its partition still rolls at the
 * same points as the reference, which makes no index, and the later files wait for their jobs.
 */
static int test_rolls_wait_for_the_seal(void)
{
	for (int manual = 1; manual >= 0; manual--) {
		CHECK(run_case(3, manual != 0, 4, KB, 600, 12, 256u * KB, 0, 1) == 0);
	}

	return 0;
}

/* Many messages per partition fill the slot ring; one entry is larger than the ring. */
/* More slots than the ring holds, so the apply waits on the writer, and the files roll. */
static int test_full_ring(void)
{
	for (int manual = 1; manual >= 0; manual--) {
		rr_topic_def_t d = make_def(1, MB);
		rr_apply_t *r;
		rr_apply_t *w;
		rr_topic_reader_t *reader = NULL;
		uint64_t next = 1;
		uint32_t rolls = 0;

		CHECK(setup(0, 0) == 0);
		CHECK(new_apply(&ref, ref_buf, 0, false, &d, &r) == 0);
		CHECK(new_apply(&app, app_buf, 1, manual != 0, &d, &w) == 0);
		CHECK(rr_topic_reader_open(app.dir, 1, NULL, 1, &reader) == RR_OK);

		for (uint64_t n = 2; n < 14; n++) {
			rr_txlog_entry_t e;

			CHECK(make_commit(n, 4096, 64, &e) == 0);
			CHECK(rr_apply_entry(r, &e) == RR_OK);
			CHECK(rr_apply_entry(w, &e) == RR_OK);
			release_written(w);
		}

		CHECK(rr_apply_writers_drain(w) == RR_OK);
		CHECK(read_to(reader, atomic_load(rr_apply_topic_visible(w, TOPIC)), &next) == 0);
		CHECK(next == 1u + 12u * 4096u);
		rr_topic_reader_close(reader);
		rr_apply_destroy(r);
		rr_apply_destroy(w);
		CHECK(same_files(1, &rolls) == 0);
		CHECK(rolls > 0);
		clean();
	}

	return 0;
}

/* A run larger than the ring is written after the runs queued before it. */
static int test_large_run(void)
{
	for (int manual = 1; manual >= 0; manual--) {
		rr_topic_def_t d = make_def(1, 64u * MB);
		rr_apply_t *r;
		rr_apply_t *w;
		rr_topic_reader_t *reader = NULL;
		uint64_t next = 1;
		uint32_t rolls = 0;

		CHECK(setup(0, 0) == 0);
		CHECK(new_apply(&ref, ref_buf, 0, false, &d, &r) == 0);
		CHECK(new_apply(&app, app_buf, 1, manual != 0, &d, &w) == 0);
		CHECK(rr_topic_reader_open(app.dir, 1, NULL, 1, &reader) == RR_OK);

		for (uint64_t n = 2; n < 6; n++) {
			rr_txlog_entry_t e;

			CHECK(make_commit(n, 4096, 64, &e) == 0);
			CHECK(rr_apply_entry(r, &e) == RR_OK);
			CHECK(rr_apply_entry(w, &e) == RR_OK);
		}

		rr_txlog_entry_t big;

		CHECK(make_commit(6, MSGS_MAX, 64, &big) == 0);
		CHECK(rr_apply_entry(r, &big) == RR_OK);
		CHECK(rr_apply_entry(w, &big) == RR_OK);
		CHECK(rr_apply_writers_drain(w) == RR_OK);
		CHECK(read_to(reader, atomic_load(rr_apply_topic_visible(w, TOPIC)), &next) == 0);
		CHECK(next == 1u + 4u * 4096u + MSGS_MAX);
		rr_topic_reader_close(reader);
		rr_apply_destroy(r);
		rr_apply_destroy(w);
		CHECK(same_files(1, &rolls) == 0);
		clean();
	}

	return 0;
}

static const uint8_t *owner_hash(void)
{
	static const char principal[] = "spiffe://example.org/writer";
	static uint8_t owner[RR_PRINCIPAL_HASH_BYTES];

	if (rr_principal_hash((const uint8_t *) principal, sizeof(principal) - 1, owner) != RR_OK) {
		memset(owner, 0, sizeof(owner));
	}

	return owner;
}

/* A PREPARE entry at index n with the messages of make_msgs. */
static int make_prepare(uint64_t n, uint32_t count, uint32_t size, rr_txlog_entry_t *e)
{
	CHECK(n < ENTRIES_MAX && prepared[n] == NULL);
	make_msgs(n, count, size);

	uint8_t *out = scratch;
	size_t pos = rr_txn_prepare_head_encode(out, count, 1, n, 1000u * n, owner_hash());

	CHECK(pos > 0);

	for (uint32_t i = 0; i < count; i++) {
		size_t used = 0;

		rr_put_le32(out + pos, msgs[i].topic_id);
		pos += RR_TXN_MSG_PREFIX_BYTES;
		CHECK(rr_record_encode(&msgs[i].rec, out + pos, RR_TXN_ENTRY_MAX_BYTES - pos, &used) ==
		      RR_OK);
		pos += used;
	}

	prepared[n] = rr_alloc(RR_MEM_TXN, pos);
	CHECK(prepared[n] != NULL);
	memcpy(prepared[n], out, pos);
	prepared_len[n] = pos;
	*e = entry_of(n, RR_TXLOG_PREPARE, prepared[n], pos);
	return 0;
}

/*
 * Two transactions commit back to back while manual writers wait: each decision reads its PREPARE
 * into one reused buffer, so its runs must take a copy.
 */
static int test_decision_runs_copy(void)
{
	rr_topic_def_t d = make_def(4, 64u * MB);
	rr_apply_t *r;
	rr_apply_t *w;
	static uint8_t dec[ENTRIES_MAX][RR_TXN_DECISION_BYTES];
	uint32_t rolls = 0;

	CHECK(setup(0, 0) == 0);
	CHECK(new_apply(&ref, ref_buf, 0, false, &d, &r) == 0);
	CHECK(new_apply(&app, app_buf, 3, true, &d, &w) == 0);

	for (uint64_t n = 2; n < 4; n++) {
		rr_txlog_entry_t e;

		/* The second prepare is smaller, so its read reuses the first one's buffer in place. */
		CHECK(make_prepare(n, 300, 200u * (6u - (uint32_t) n), &e) == 0);
		CHECK(rr_apply_entry(r, &e) == RR_OK);
		CHECK(rr_apply_entry(w, &e) == RR_OK);
	}

	for (uint64_t n = 4; n < 6; n++) {
		rr_txn_decision_encode(dec[n], 1, n - 2u, 1000u * n, n - 2u);

		rr_txlog_entry_t e = entry_of(n, RR_TXLOG_COMMIT, dec[n], RR_TXN_DECISION_BYTES);

		CHECK(rr_apply_entry(r, &e) == RR_OK);
		CHECK(rr_apply_entry(w, &e) == RR_OK);
	}

	CHECK(atomic_load(rr_apply_topic_visible(w, TOPIC)) == 1);
	CHECK(rr_apply_writers_drain(w) == RR_OK);
	CHECK(atomic_load(rr_apply_topic_visible(w, TOPIC)) == 601);
	CHECK(atomic_load(rr_apply_topic_visible(r, TOPIC)) == 601);
	rr_apply_destroy(r);
	rr_apply_destroy(w);
	CHECK(same_files(4, &rolls) == 0);
	clean();
	return 0;
}

/* The sync writes every queued run before it syncs; the stop writes them before it ends. */
static int test_sync_and_stop_drain(void)
{
	rr_topic_def_t d = make_def(4, 64u * MB);
	rr_apply_t *r;
	rr_apply_t *w;
	rr_topic_reader_t *reader = NULL;
	uint64_t next = 1;
	uint64_t synced = 0;
	uint32_t rolls = 0;

	CHECK(setup(0, 0) == 0);
	CHECK(new_apply(&ref, ref_buf, 0, false, &d, &r) == 0);
	CHECK(new_apply(&app, app_buf, 2, true, &d, &w) == 0);
	CHECK(rr_topic_reader_open(app.dir, 4, NULL, 1, &reader) == RR_OK);

	for (uint64_t n = 2; n < 5; n++) {
		rr_txlog_entry_t e;

		CHECK(make_commit(n, 500, KB, &e) == 0);
		CHECK(rr_apply_entry(r, &e) == RR_OK);
		CHECK(rr_apply_entry(w, &e) == RR_OK);
	}

	CHECK(rr_apply_written_index(w) == 1);
	CHECK(rr_apply_sync(w, &synced) == RR_OK && synced == 4);
	CHECK(rr_apply_written_index(w) == 4);
	CHECK(read_to(reader, 1501, &next) == 0);

	for (uint64_t n = 5; n < 8; n++) {
		rr_txlog_entry_t e;

		CHECK(make_commit(n, 500, KB, &e) == 0);
		CHECK(rr_apply_entry(r, &e) == RR_OK);
		CHECK(rr_apply_entry(w, &e) == RR_OK);
	}

	rr_apply_writers_stop(w);
	CHECK(read_to(reader, 3001, &next) == 0);
	CHECK(atomic_load(rr_apply_topic_visible(w, TOPIC)) == 3001);
	rr_topic_reader_close(reader);
	rr_apply_destroy(r);
	rr_apply_destroy(w);
	CHECK(same_files(4, &rolls) == 0);
	clean();
	return 0;
}

/* A writer whose roll fails reports it: the apply stops and visible stays below the entry. */
static int test_writer_failure_stops_the_apply(void)
{
	for (int manual = 1; manual >= 0; manual--) {
		rr_topic_def_t d = make_def(2, 64u * KB);
		rr_apply_t *w;
		rr_txlog_entry_t e;
		uint64_t n = 2;

		CHECK(setup(0, 0) == 0);
		CHECK(new_apply(&app, app_buf, 2, manual != 0, &d, &w) == 0);
		CHECK(make_commit(n++, 200, KB, &e) == 0);
		CHECK(rr_apply_entry(w, &e) == RR_OK);
		CHECK(rr_apply_writers_drain(w) == RR_OK);
		CHECK(atomic_load(rr_apply_topic_visible(w, TOPIC)) == 201);
		app.fail_roll_part = 1;
		CHECK(make_commit(n++, 200, KB, &e) == 0);
		CHECK(rr_apply_entry(w, &e) == RR_OK);
		CHECK(rr_apply_writers_drain(w) == RR_ERR_IO);
		CHECK(atomic_load(rr_apply_topic_visible(w, TOPIC)) == 201);
		CHECK(make_commit(n, 200, KB, &e) == 0);
		CHECK(rr_apply_entry(w, &e) == RR_ERR_IO);
		rr_apply_destroy(w);
		clean();
	}

	return 0;
}

/* Apply COMMIT entries first to end - 1 to a (and to r when it is not NULL). */
static int apply_range(rr_apply_t *r, rr_apply_t *a, uint64_t first, uint64_t end)
{
	for (uint64_t n = first; n < end; n++) {
		rr_txlog_entry_t e;

		CHECK(make_commit(n, 300, KB, &e) == 0);
		CHECK(r == NULL || rr_apply_entry(r, &e) == RR_OK);
		CHECK(rr_apply_entry(a, &e) == RR_OK);
	}

	return 0;
}

/* The saved state of the topic in w matches the reference: offsets, sequence and file sizes. */
static int same_checkpoint(const rr_meta_t *ref_m, const rr_meta_t *w_m, uint32_t parts)
{
	const rr_meta_topic_t *a = rr_meta_find_topic(ref_m, TOPIC);
	const rr_meta_topic_t *b = rr_meta_find_topic(w_m, TOPIC);

	CHECK(a != NULL && b != NULL && w_m->applied_index == ref_m->applied_index);
	CHECK(a->next_seq == b->next_seq && b->partition_count == parts);

	for (uint32_t p = 0; p < parts; p++) {
		CHECK(b->next_offsets[p] == a->next_offsets[p]);
		CHECK(b->active_bytes[p] == a->active_bytes[p] && b->active_bytes[p] != 0);
	}

	return 0;
}

/* A checkpoint begun at X saves the sizes at X while later runs and rolls keep being written. */
static int test_checkpoint_at_the_barrier(void)
{
	static const uint32_t counts[] = {1, 3};

	for (int manual = 1; manual >= 0; manual--) {
		for (size_t c = 0; c < sizeof(counts) / sizeof(counts[0]); c++) {
			rr_topic_def_t d = make_def(8, 64u * KB);
			rr_apply_t *r;
			rr_apply_t *w;
			rr_meta_t mr;
			rr_meta_t mw;
			uint64_t index = 0;
			bool ready = false;
			bool grew = false;

			CHECK(setup(0, 0) == 0);
			CHECK(new_apply(&ref, ref_buf, 0, false, &d, &r) == 0);
			CHECK(new_apply(&app, app_buf, counts[c], manual != 0, &d, &w) == 0);
			CHECK(apply_range(r, w, 2, 6) == 0);
			rr_meta_init(&mr, GROUP);
			rr_meta_init(&mw, GROUP);
			CHECK(rr_apply_checkpoint(r, &mr) == RR_OK && mr.applied_index == 5);
			CHECK(rr_apply_checkpoint_begin(w, &index) == RR_OK && index == 5);
			CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_OK && (!ready || manual == 0));
			CHECK(apply_range(NULL, w, 6, 10) == 0);
			CHECK(rr_apply_writeback_all(w) == RR_OK);
			CHECK(rr_apply_writers_drain(w) == RR_OK);
			CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_OK && ready);
			CHECK(rr_apply_checkpoint_finish(w, &mw) == RR_OK);
			CHECK(same_checkpoint(&mr, &mw, 8) == 0);

			const rr_meta_topic_t *t = rr_meta_find_topic(&mw, TOPIC);

			for (uint32_t p = 0; p < 8; p++) {
				grew = grew || rr_segment_size_bytes(app.seg[p]) != t->active_bytes[p] ||
				       app.files[p] > 1;
			}

			CHECK(grew);
			CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_ERR_INVALID);
			rr_meta_free(&mr);
			rr_meta_free(&mw);
			rr_apply_destroy(r);
			rr_apply_destroy(w);
			clean();
		}
	}

	return 0;
}

/* An abandoned checkpoint's late syncs are ignored; a waiting checkpoint replaces a pending one. */
static int test_checkpoint_abandon(void)
{
	for (int manual = 1; manual >= 0; manual--) {
		rr_topic_def_t d = make_def(8, 64u * KB);
		rr_apply_t *r;
		rr_apply_t *w;
		rr_meta_t mr;
		rr_meta_t mw;
		uint64_t index = 0;
		bool ready = false;

		CHECK(setup(0, 0) == 0);
		CHECK(new_apply(&ref, ref_buf, 0, false, &d, &r) == 0);
		CHECK(new_apply(&app, app_buf, 3, manual != 0, &d, &w) == 0);
		rr_meta_init(&mr, GROUP);
		rr_meta_init(&mw, GROUP);
		CHECK(apply_range(r, w, 2, 4) == 0);
		CHECK(rr_apply_checkpoint_begin(w, &index) == RR_OK && index == 3);
		rr_apply_checkpoint_abandon(w);
		CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_ERR_INVALID);
		CHECK(apply_range(r, w, 4, 6) == 0);
		CHECK(rr_apply_checkpoint_begin(w, &index) == RR_OK && index == 5);
		CHECK(rr_apply_checkpoint(r, &mr) == RR_OK);
		CHECK(apply_range(r, w, 6, 7) == 0);
		CHECK(rr_apply_writers_drain(w) == RR_OK);
		CHECK(rr_apply_checkpoint_finish(w, &mw) == RR_OK);
		CHECK(same_checkpoint(&mr, &mw, 8) == 0);

		CHECK(apply_range(r, w, 7, 9) == 0);
		CHECK(rr_apply_checkpoint_begin(w, &index) == RR_OK && index == 8);
		CHECK(apply_range(r, w, 9, 10) == 0);
		CHECK(rr_apply_checkpoint(w, &mw) == RR_OK && mw.applied_index == 9);
		CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_ERR_INVALID);
		CHECK(rr_apply_checkpoint(r, &mr) == RR_OK);
		CHECK(same_checkpoint(&mr, &mw, 8) == 0);
		rr_meta_free(&mr);
		rr_meta_free(&mw);
		rr_apply_destroy(r);
		rr_apply_destroy(w);
		clean();
	}

	return 0;
}

/*
 * With a backlog, runs that find the ring full wait behind it and the apply goes on: nothing is
 * written, the applied index moves, and a checkpoint barrier waits behind them in order.
 */
static int test_busy_writer_parks(void)
{
	for (int manual = 1; manual >= 0; manual--) {
		rr_topic_def_t d = make_def(1, MB);
		rr_apply_t *r;
		rr_apply_t *w;
		rr_topic_reader_t *reader = NULL;
		rr_meta_t mr;
		rr_meta_t mw;
		uint64_t next = 1;
		uint64_t index = 0;
		uint32_t rolls = 0;
		bool ready = false;

		CHECK(setup(0, 0) == 0);
		backlog_limit = 64u * MB;
		CHECK(new_apply(&ref, ref_buf, 0, false, &d, &r) == 0);
		CHECK(new_apply(&app, app_buf, 1, manual != 0, &d, &w) == 0);
		backlog_limit = 0;
		CHECK(rr_topic_reader_open(app.dir, 1, NULL, 1, &reader) == RR_OK);

		uint64_t before = atomic_load(rr_apply_topic_visible(w, TOPIC));

		for (uint64_t n = 2; n < 14; n++) {
			rr_txlog_entry_t e;

			CHECK(make_commit(n, 4096, 64, &e) == 0);
			CHECK(rr_apply_entry(r, &e) == RR_OK);
			CHECK(rr_apply_entry(w, &e) == RR_OK);
		}

		CHECK(rr_apply_applied_index(w) == 13);
		rr_meta_init(&mr, GROUP);
		rr_meta_init(&mw, GROUP);
		CHECK(rr_apply_checkpoint(r, &mr) == RR_OK && mr.applied_index == 13);
		CHECK(rr_apply_checkpoint_begin(w, &index) == RR_OK && index == 13);

		if (manual) {
			uint64_t used = atomic_load(&backlog_used);

			/* The ring holds 8 of the 12 entries. */
			CHECK(atomic_load(rr_apply_topic_visible(w, TOPIC)) == before);
			CHECK(rr_apply_written_index(w) < 2);
			CHECK(used > 4u * 4096u * 64u && used <= 64u * MB);
			CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_OK && !ready);
		}

		CHECK(rr_apply_writers_drain(w) == RR_OK);
		CHECK(atomic_load(&backlog_used) == 0);
		CHECK(rr_apply_written_index(w) == 13);
		CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_OK && ready);
		CHECK(rr_apply_checkpoint_finish(w, &mw) == RR_OK);
		CHECK(same_checkpoint(&mr, &mw, 1) == 0);
		CHECK(read_to(reader, atomic_load(rr_apply_topic_visible(w, TOPIC)), &next) == 0);
		CHECK(next == 1u + 12u * 4096u);
		rr_meta_free(&mr);
		rr_meta_free(&mw);
		rr_topic_reader_close(reader);
		rr_apply_destroy(r);
		rr_apply_destroy(w);
		CHECK(same_files(1, &rolls) == 0);
		CHECK(rolls > 0);
		clean();
	}

	return 0;
}

/* At the limit of the backlog the apply waits on the writer, and the backlog stays below it. */
static int test_backlog_limit(void)
{
	rr_topic_def_t d = make_def(1, MB);
	rr_apply_t *r;
	rr_apply_t *w;
	rr_topic_reader_t *reader = NULL;
	uint64_t next = 1;
	uint64_t most = 0;
	uint32_t rolls = 0;

	CHECK(setup(0, 0) == 0);
	backlog_limit = MB;
	CHECK(new_apply(&ref, ref_buf, 0, false, &d, &r) == 0);
	CHECK(new_apply(&app, app_buf, 1, true, &d, &w) == 0);
	backlog_limit = 0;
	CHECK(rr_topic_reader_open(app.dir, 1, NULL, 1, &reader) == RR_OK);

	uint64_t before = atomic_load(rr_apply_topic_visible(w, TOPIC));

	for (uint64_t n = 2; n < 14; n++) {
		rr_txlog_entry_t e;

		CHECK(make_commit(n, 4096, 64, &e) == 0);
		CHECK(rr_apply_entry(r, &e) == RR_OK);
		CHECK(rr_apply_entry(w, &e) == RR_OK);

		uint64_t used = atomic_load(&backlog_used);

		most = used > most ? used : most;
		release_written(w);
	}

	/* One entry is about 0.5 MB: one waits, the next finds the limit and the apply writes. */
	CHECK(most > 4096u * 64u && most <= MB);
	CHECK(atomic_load(rr_apply_topic_visible(w, TOPIC)) > before);
	CHECK(rr_apply_writers_drain(w) == RR_OK);
	CHECK(atomic_load(&backlog_used) == 0);
	CHECK(read_to(reader, atomic_load(rr_apply_topic_visible(w, TOPIC)), &next) == 0);
	CHECK(next == 1u + 12u * 4096u);
	rr_topic_reader_close(reader);
	rr_apply_destroy(r);
	rr_apply_destroy(w);
	CHECK(same_files(1, &rolls) == 0);
	clean();
	return 0;
}

#ifdef RR_TEST_HOOKS
/* Drain until it gives want: a writer thread tries again on its own, at most a second later. */
static int drain_until(rr_apply_t *w, rr_status_t want)
{
	for (int i = 0; i < 4000; i++) {
		if (rr_apply_writers_drain(w) == want) {
			return 0;
		}

		rr_clock_sleep_ms(1);
	}

	fprintf(stderr, "FAIL the drain never gave status %d\n", (int) want);
	return 1;
}

/* Drain until the writer took the failure the hook had left: one try more. */
static int wait_fail_taken(rr_apply_t *w)
{
	for (int i = 0; i < 4000 && atomic_load(&fail_runs) != 0; i++) {
		CHECK(rr_apply_writers_drain(w) != RR_OK);
		rr_clock_sleep_ms(1);
	}

	CHECK(atomic_load(&fail_runs) == 0);
	return 0;
}

/*
 * A run that finds the disk full (or no memory) stays queued: the drain gives the status without
 * a wait, the apply is not broken, the run is tried again only once a second passed on the
 * writers' clock, and once it is written every file is the reference's.
 */
static int test_stall_and_retry(void)
{
	rr_status_t kinds[2] = {RR_ERR_NOSPACE, RR_ERR_NOMEM};

	for (int k = 0; k < 2; k++) {
		for (int manual = 1; manual >= 0; manual--) {
			rr_topic_def_t d = make_def(2, 256u * KB);
			rr_apply_t *r;
			rr_apply_t *w;
			rr_topic_reader_t *reader = NULL;
			uint64_t next = 1;
			uint32_t rolls = 0;
			rr_status_t why = RR_OK;
			uint64_t since = 0;

			CHECK(setup(0, 0) == 0);
			CHECK(new_apply(&ref, ref_buf, 0, false, &d, &r) == 0);
			CHECK(new_apply(&app, app_buf, 1, manual != 0, &d, &w) == 0);
			CHECK(rr_topic_reader_open(app.dir, 2, NULL, 1, &reader) == RR_OK);
			CHECK(apply_range(r, w, 2, 5) == 0);
			CHECK(rr_apply_writers_drain(w) == RR_OK);
			CHECK(!rr_apply_writers_stalled(w, &why, &since));

			uint64_t start = atomic_load(&clock_us);

			atomic_store(&fail_st, (int) kinds[k]);
			atomic_store(&fail_runs, 2u);
			CHECK(apply_range(r, w, 5, 8) == 0);
			CHECK(drain_until(w, kinds[k]) == 0);
			CHECK(rr_apply_writers_stalled(w, &why, &since) && why == kinds[k] && since == start);
			CHECK(atomic_load(&fail_runs) == 1u);

			/* Not before the second is over, also when the apply comes back. */
			atomic_store(&clock_us, start + 999999u);
			CHECK(rr_apply_writers_drain(w) == kinds[k]);
			CHECK(rr_apply_writers_poll(w) == RR_OK);
			rr_clock_sleep_ms(manual != 0 ? 0u : 20u);
			CHECK(atomic_load(&fail_runs) == 1u);

			atomic_store(&clock_us, start + 1000000u);
			CHECK(wait_fail_taken(w) == 0);
			CHECK(rr_apply_writers_drain(w) == kinds[k]);
			CHECK(rr_apply_writers_stalled(w, &why, &since) && since == start);

			CHECK(apply_range(r, w, 8, 10) == 0);
			atomic_store(&clock_us, start + 2000000u);
			CHECK(drain_until(w, RR_OK) == 0);
			CHECK(!rr_apply_writers_stalled(w, &why, &since));
			CHECK(rr_apply_writers_drain(w) == RR_OK && rr_apply_written_index(w) == 9u);
			CHECK(read_to(reader, atomic_load(rr_apply_topic_visible(w, TOPIC)), &next) == 0);
			CHECK(next == atomic_load(rr_apply_topic_visible(r, TOPIC)) && next > 1);
			rr_topic_reader_close(reader);
			rr_apply_destroy(r);
			rr_apply_destroy(w);
			CHECK(same_files(2, &rolls) == 0 && rolls > 0);
			clean();
		}
	}

	return 0;
}

/* Apply entry n to the reference; true in *rolled when its files of partition 0 grew. */
static int ref_entry(rr_apply_t *r, uint64_t n, rr_txlog_entry_t *e, bool *rolled)
{
	uint32_t files = ref.files[0];

	CHECK(make_commit(n, 300, KB, e) == 0);
	CHECK(rr_apply_entry(r, e) == RR_OK);
	*rolled = ref.files[0] != files;
	return 0;
}

/*
 * A run whose roll is done but whose append finds the disk full: the retry appends to the new
 * file and does not roll again. Its sync of the old file is the first write the hook counts.
 */
static int test_roll_kept(void)
{
	for (int manual = 1; manual >= 0; manual--) {
		rr_topic_def_t d = make_def(1, 256u * KB);
		rr_apply_t *r;
		rr_apply_t *w;
		uint32_t rolls = 0;
		bool rolled = false;
		rr_txlog_entry_t e;
		uint64_t n = 2;

		CHECK(setup(0, 0) == 0);
		CHECK(new_apply(&ref, ref_buf, 0, false, &d, &r) == 0);
		CHECK(new_apply(&app, app_buf, 1, manual != 0, &d, &w) == 0);

		for (; !rolled; n++) {
			CHECK(ref_entry(r, n, &e, &rolled) == 0);

			if (rolled) {
				rr_storage_test_segment_fail(2, RR_ERR_NOSPACE);
			}

			CHECK(rr_apply_entry(w, &e) == RR_OK);
			CHECK(drain_until(w, rolled ? RR_ERR_NOSPACE : RR_OK) == 0);
		}

		rr_storage_test_segment_fail(0, RR_OK);
		CHECK(app.files[0] == ref.files[0]);
		atomic_store(&clock_us, atomic_load(&clock_us) + 1000000u);
		CHECK(drain_until(w, RR_OK) == 0);
		CHECK(app.files[0] == ref.files[0]);
		CHECK(make_commit(n, 300, KB, &e) == 0);
		CHECK(rr_apply_entry(r, &e) == RR_OK && rr_apply_entry(w, &e) == RR_OK);
		CHECK(rr_apply_writers_drain(w) == RR_OK);
		CHECK(atomic_load(rr_apply_topic_visible(w, TOPIC)) ==
		      atomic_load(rr_apply_topic_visible(r, TOPIC)));
		rr_apply_destroy(r);
		rr_apply_destroy(w);
		CHECK(same_files(1, &rolls) == 0 && rolls > 0);
		clean();
	}

	return 0;
}

/*
 * Entries past what a stalled writer's ring holds wait in its spill and are applied without a
 * wait. A writeback skips the stalled writer. The payloads they read stay until they are written.
 */
static int test_spill(void)
{
	for (int manual = 1; manual >= 0; manual--) {
		rr_topic_def_t d = make_def(1, MB);
		rr_apply_t *r;
		rr_apply_t *w;
		rr_topic_reader_t *reader = NULL;
		uint64_t next = 1;
		uint32_t rolls = 0;

		CHECK(setup(0, 0) == 0);
		CHECK(new_apply(&ref, ref_buf, 0, false, &d, &r) == 0);
		CHECK(new_apply(&app, app_buf, 1, manual != 0, &d, &w) == 0);
		CHECK(rr_topic_reader_open(app.dir, 1, NULL, 1, &reader) == RR_OK);
		atomic_store(&fail_st, (int) RR_ERR_NOSPACE);
		atomic_store(&fail_runs, 1000000u);

		/* The ring holds 8 of these: 4 more spill. */
		for (uint64_t n = 2; n < 14; n++) {
			rr_txlog_entry_t e;

			CHECK(make_commit(n, 4096, 64, &e) == 0);
			CHECK(rr_apply_entry(r, &e) == RR_OK);
			CHECK(rr_apply_entry(w, &e) == RR_OK);
			CHECK(rr_apply_writeback_all(w) == RR_OK);
			release_written(w);
		}

		CHECK(rr_apply_written_index(w) == 1);
		CHECK(rr_apply_writers_drain(w) == RR_ERR_NOSPACE);
		atomic_store(&fail_runs, 0u);
		atomic_store(&clock_us, atomic_load(&clock_us) + 1000000u);

		/* The writer empties its ring; only the apply moves the spill, so written stops at 9. */
		for (int i = 0; i < 10000 && manual == 0 && rr_apply_written_index(w) < 9u; i++) {
			rr_clock_sleep_ms(1);
		}

		rr_clock_sleep_ms(manual != 0 ? 0u : 20u);
		CHECK(manual != 0 || rr_apply_written_index(w) == 9u);
		CHECK(drain_until(w, RR_OK) == 0);
		CHECK(rr_apply_written_index(w) == 13u);
		release_written(w);
		CHECK(read_to(reader, atomic_load(rr_apply_topic_visible(w, TOPIC)), &next) == 0);
		CHECK(next == 1u + 12u * 4096u);
		rr_topic_reader_close(reader);
		rr_apply_destroy(r);
		rr_apply_destroy(w);
		CHECK(same_files(1, &rolls) == 0 && rolls > 0);
		clean();
	}

	return 0;
}

/* Runs that waited for a busy writer which then stalled give their backlog back at the stop. */
static int test_stop_stalled_backlog(void)
{
	rr_topic_def_t d = make_def(1, MB);
	rr_apply_t *w;
	rr_txlog_entry_t e;

	CHECK(setup(0, 0) == 0);
	backlog_limit = 64u * MB;
	CHECK(new_apply(&app, app_buf, 1, true, &d, &w) == 0);
	backlog_limit = 0;

	for (uint64_t n = 2; n < 12; n++) {
		CHECK(make_commit(n, 4096, 64, &e) == 0);
		CHECK(rr_apply_entry(w, &e) == RR_OK);
	}

	CHECK(atomic_load(&backlog_used) > 0);
	atomic_store(&fail_st, (int) RR_ERR_NOSPACE);
	atomic_store(&fail_runs, 1000000u);
	CHECK(rr_apply_writers_drain(w) == RR_ERR_NOSPACE);
	CHECK(atomic_load(&backlog_used) > 0);
	rr_apply_destroy(w);
	atomic_store(&fail_runs, 0u);
	CHECK(atomic_load(&backlog_used) == 0);
	free_kept();
	close_side(&app);
	clean();
	return 0;
}

/*
 * A stalled writer stops without its runs: the ones in the ring, the spilled ones, and a roll the
 * stalled run made are all let go. The memory of the apply's tag comes back to where it was.
 */
static int test_stop_stalled(void)
{
	for (int manual = 1; manual >= 0; manual--) {
		rr_topic_def_t d = make_def(1, 256u * KB);
		rr_apply_t *r;
		rr_apply_t *w;
		rr_txlog_entry_t e;
		bool rolled = false;
		uint64_t n = 2;
		rr_mem_stats_t before;
		rr_mem_stats_t after;

		CHECK(setup(0, 0) == 0);
		rr_mem_get_stats(RR_MEM_TXN, &before);
		CHECK(new_apply(&ref, ref_buf, 0, false, &d, &r) == 0);
		CHECK(new_apply(&app, app_buf, 1, manual != 0, &d, &w) == 0);

		for (; !rolled; n++) {
			CHECK(ref_entry(r, n, &e, &rolled) == 0);

			if (rolled) {
				rr_storage_test_segment_fail(2, RR_ERR_NOSPACE);
			}

			CHECK(rr_apply_entry(w, &e) == RR_OK);
			CHECK(drain_until(w, rolled ? RR_ERR_NOSPACE : RR_OK) == 0);
		}

		rr_storage_test_segment_fail(0, RR_OK);
		atomic_store(&fail_st, (int) RR_ERR_NOSPACE);
		atomic_store(&fail_runs, 1000000u);

		for (uint64_t end = n + 10; n < end; n++) {
			CHECK(make_commit(n, 4096, 64, &e) == 0);
			CHECK(rr_apply_entry(w, &e) == RR_OK);
		}

		rr_apply_destroy(r);
		rr_apply_destroy(w);
		atomic_store(&fail_runs, 0u);
		free_kept();
		close_side(&ref);
		close_side(&app);
		rr_mem_get_stats(RR_MEM_TXN, &after);
		CHECK(after.used_bytes == before.used_bytes);
		clean();
	}

	return 0;
}

/*
 * A drop that finds a stalled writer is applied: the writer holds the topic's table until it passes
 * the entry, and the destroy forgets the drop with nothing left behind.
 */
static int test_drop_after_stall(void)
{
	for (int manual = 1; manual >= 0; manual--) {
		rr_topic_def_t d = make_def(1, MB);
		rr_apply_t *w;
		rr_txlog_entry_t e;
		rr_drop_t drop = {.topic_id = TOPIC};
		uint8_t pay[RR_DROP_PAYLOAD_MAX_BYTES];
		size_t len = 0;
		rr_mem_stats_t before;
		rr_mem_stats_t after;

		CHECK(setup(0, 0) == 0);
		rr_mem_get_stats(RR_MEM_TXN, &before);
		CHECK(new_apply(&app, app_buf, 1, manual != 0, &d, &w) == 0);
		atomic_store(&fail_st, (int) RR_ERR_NOSPACE);
		atomic_store(&fail_runs, 1000000u);
		CHECK(make_commit(2, 100, 64, &e) == 0);
		CHECK(rr_apply_entry(w, &e) == RR_OK);
		CHECK(drain_until(w, RR_ERR_NOSPACE) == 0);
		snprintf(drop.name, sizeof(drop.name), "%s", d.name);
		CHECK(rr_drop_encode(&drop, pay, &len) == RR_OK);
		e = entry_of(3, RR_TXLOG_TOPIC_DROP, pay, len);
		CHECK(rr_apply_entry(w, &e) == RR_OK);
		CHECK(rr_apply_topic_count(w) == 0);
		CHECK(rr_apply_writers_drain(w) == RR_ERR_NOSPACE);
		rr_apply_destroy(w);
		atomic_store(&fail_runs, 0u);
		free_kept();
		close_side(&app);
		rr_mem_get_stats(RR_MEM_TXN, &after);
		CHECK(after.used_bytes == before.used_bytes);
		clean();
	}

	return 0;
}
#endif

int main(void)
{
	rr_header_t h = {
	    .name = "trace", .name_len = 5, .value = (const uint8_t *) "abc123", .value_len = 6};

	values = rr_alloc(RR_MEM_TXN, RR_MESSAGE_HARD_MAX_BYTES + 256u);
	scratch = rr_alloc(RR_MEM_TXN, RR_TXN_ENTRY_MAX_BYTES);
	CHECK(values != NULL && scratch != NULL);
	CHECK(rr_hdrblock_encode(&h, 1, hdr, sizeof(hdr), &hdr_len) == RR_OK);

	for (size_t i = 0; i < RR_MESSAGE_HARD_MAX_BYTES + 256u; i++) {
		values[i] = (uint8_t) (i * 131u + 17u);
	}

	ref.fail_roll_part = -1;
	app.fail_roll_part = -1;

	int failed = 0;

	failed |= test_same_files();
	failed |= test_rolls_wait_for_the_seal();
	failed |= test_full_ring();
	failed |= test_busy_writer_parks();
	failed |= test_backlog_limit();
	failed |= test_large_run();
	failed |= test_decision_runs_copy();
	failed |= test_sync_and_stop_drain();
	failed |= test_writer_failure_stops_the_apply();
	failed |= test_checkpoint_at_the_barrier();
	failed |= test_checkpoint_abandon();
#ifdef RR_TEST_HOOKS
	failed |= test_stall_and_retry();
	failed |= test_roll_kept();
	failed |= test_spill();
	failed |= test_stop_stalled();
	failed |= test_stop_stalled_backlog();
	failed |= test_drop_after_stall();
#endif

	rr_free(values);
	rr_free(scratch);
	clean();

	if (failed == 0) {
		printf("apply_writers: all passed (wakes = %llu)\n",
		       (unsigned long long) atomic_load(&wakes));
	}

	return failed;
}
