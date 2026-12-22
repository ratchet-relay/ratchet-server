/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ratchet/abi/ext.h"
#include "ratchet/abi/rr_ext_hooks.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/limits.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/alter_payload.h"
#include "ratchet/format/detach_payload.h"
#include "ratchet/format/drop_payload.h"
#include "ratchet/format/ext_payload.h"
#include "ratchet/format/hdrblock.h"
#include "ratchet/format/partition.h"
#include "ratchet/format/principal_hash.h"
#include "ratchet/format/record.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/format/txn_payload.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/dl.h"
#include "ratchet/platform/fd_limit.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/metafile.h"
#include "ratchet/storage/segment.h"
#include "ratchet/storage/segment_files.h"
#include "ratchet/storage/topic_reader.h"
#include "ratchet/txn/apply.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR_NAME "test_apply_store.d"
#define GROUP 3u
#define TOPIC 1u
#define PARTS_MAX 64u
#define FILES_MAX 512u
#define MSGS_MAX 4096u
#define KEPT_MAX 128u
#define PREPARED_MAX 64u
#define JOBS_MAX 4096u
#define KB 1024u
#define MB (1024u * 1024u)
#define TOPIC2 2u
#define COLD_MAX 1024u
#define COLD_HEAD 8u /* bytes of a cold buffer before each payload, as a block header takes */

/* A sealed file handed to start_seal: the job never ends, so its ids are freed at clean. */
typedef struct job {
	rr_idset_t *ids;
	uint32_t part;
	uint64_t base;
	uint64_t below;
} job_t;

/* The files of one apply: the reference stores inline (no store), the other one on a store. */
typedef struct side {
	const char *dir;
	rr_segment_t *seg[PARTS_MAX];
	uint64_t bases[PARTS_MAX][FILES_MAX];
	uint32_t files[PARTS_MAX];
	job_t jobs[JOBS_MAX];
	uint32_t job_count;
	uint32_t drops;      /* drop calls */
	uint32_t drop_files; /* drop_files calls */
	uint32_t drop_files_before_drop;
	rr_segment_t *seg2;      /* the one partition of TOPIC2 */
	atomic_uint blob_writes; /* ext_blob_write calls */
	uint8_t blob[8];         /* the last blob written, and its size */
	size_t blob_len;
} side_t;

static uint8_t ref_buf[RR_SEGMENT_BUF_BYTES];
static uint8_t app_buf[RR_SEGMENT_BUF_BYTES];
static side_t ref = {.dir = DIR_NAME "/r"};
static side_t app = {.dir = DIR_NAME "/a"};

static uint8_t *values;
static uint8_t *scratch; /* RR_TXN_ENTRY_MAX_BYTES, to encode an entry */
static uint8_t hdr[64];
static size_t hdr_len;
static rr_txn_msg_t msgs[MSGS_MAX];
static uint8_t cmp_a[64 * KB];
static uint8_t cmp_b[64 * KB];

/* COMMIT payloads by n % KEPT_MAX, freed once the written index passes them. */
static uint8_t *kept[KEPT_MAX];
static uint64_t kept_index[KEPT_MAX];

/* PREPARE payloads by log index, for read_prepare. */
static uint8_t *prepared[PREPARED_MAX];
static size_t prepared_len[PREPARED_MAX];

static _Atomic uint64_t wakes;

/* The log of the cold cases: each entry by its index, as the store's cold read gives it back. */
typedef struct cold_entry {
	uint8_t *payload;
	uint32_t len;
	uint8_t kind;
} cold_entry_t;

static cold_entry_t cold_log[COLD_MAX];
static _Atomic uint64_t cold_limit;      /* the last entry decided: a read above it is refused */
static _Atomic uint32_t cold_reads;      /* entries given */
static _Atomic uint64_t cold_fail_index; /* the read of this index returns cold_fail_st */
static _Atomic int cold_fail_st;
static _Atomic uint64_t cold_wrong_index; /* the read of this index gives the entry after it */
static _Atomic uint64_t cold_wrong_group; /* the read of this index gives another group's */
static rr_apply_t *cold_hook_apply;       /* armed: the read of cold_hook_index decides an entry */
static uint64_t cold_hook_index;
static rr_txlog_entry_t cold_hook_entry;
static rr_status_t cold_hook_st;
static _Atomic uint64_t clock_us; /* the clock of a store whose mode holds it */

#ifdef RR_TEST_HOOKS
static _Atomic uint32_t fail_runs;
static _Atomic int fail_st;
/* split: the store's first writer thread to write stalls, the other waits while hold is set. */
static _Atomic bool split;
static _Atomic uint32_t split_claimed;
static _Atomic bool hold;
static _Atomic bool gate;     /* the writers of the app side wait before a run */
static _Atomic uint32_t park; /* the store waits at the end of a step: 1 the next, 2 once saved */
static _Atomic bool parked;
static _Thread_local uint32_t split_role;
#endif

static _Atomic uint32_t rolls_made;
static _Atomic uint32_t rolls_taken;

/* new_apply gives the store test_save: it counts the calls and keeps the topic of the image. */
static bool with_save;
static _Atomic uint32_t saves;
static _Atomic int save_st;
static _Atomic bool saved_on_caller;
static _Thread_local bool on_caller;
static rr_meta_t saved_image;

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
		rr_idset_destroy(s->jobs[i].ids);
	}

	if (s->seg2 != NULL) {
		rr_segment_close(s->seg2);
		s->seg2 = NULL;
	}

	s->job_count = 0;
	s->drops = 0;
	s->drop_files = 0;
	atomic_store(&s->blob_writes, 0u);
	s->blob_len = 0;
	s->drop_files_before_drop = 0;
}

static void free_kept(void)
{
	for (uint32_t i = 0; i < KEPT_MAX; i++) {
		rr_free(kept[i]);
		kept[i] = NULL;
	}

	for (uint32_t i = 0; i < PREPARED_MAX; i++) {
		rr_free(prepared[i]);
		prepared[i] = NULL;
		prepared_len[i] = 0;
	}

	for (uint32_t i = 0; i < COLD_MAX; i++) {
		rr_free(cold_log[i].payload);
		cold_log[i] = (cold_entry_t) {0};
	}

	atomic_store(&cold_limit, 0u);
	atomic_store(&cold_reads, 0u);
	atomic_store(&cold_fail_index, 0u);
	atomic_store(&cold_wrong_index, 0u);
	atomic_store(&cold_wrong_group, 0u);
	cold_hook_apply = NULL;
}

static void clean(void)
{
	close_side(&ref);
	close_side(&app);
	free_kept();
	rm_tree(DIR_NAME);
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
	st = rr_segment_create(&cfg, out);

	if (st == RR_OK) {
		s->bases[part][s->files[part]++] = base;
	}

	return st;
}

/* TOPIC2 has one partition and never rolls: its file is beside the folders of TOPIC. */
static rr_status_t open_second(side_t *s, rr_segment_t **segments)
{
	char path[256];
	rr_segment_config_t cfg = {0};

	snprintf(path, sizeof(path), "%s/second.prt", s->dir);
	cfg.path = path;
	cfg.group_id = GROUP;
	cfg.partition_map_version = 1;
	cfg.topic_id = TOPIC2;

	rr_status_t st = rr_segment_create(&cfg, &s->seg2);

	segments[0] = s->seg2;
	return st;
}

static rr_status_t op_open(void *ctx, const rr_topic_def_t *def, const uint64_t *synced_next,
                           rr_segment_t **segments)
{
	side_t *s = ctx;

	RR_UNUSED(synced_next);

	if (def->topic_id == TOPIC2) {
		return open_second(s, segments);
	}

	for (uint32_t p = 0; p < def->partition_count; p++) {
		rr_status_t st = make_file(s, p, 0, &s->seg[p]);

		if (st != RR_OK) {
			return st;
		}

		segments[p] = s->seg[p];
	}

	return RR_OK;
}

/* The thread that writes the partition: a writer, the store, or the apply thread. */
static rr_status_t op_roll(void *ctx, const rr_topic_def_t *def, uint32_t part, rr_segment_t *old,
                           rr_segment_t **fresh)
{
	side_t *s = ctx;

	RR_UNUSED(def);

	rr_status_t st = make_file(s, part, rr_segment_next_offset(old), fresh);

	if (st == RR_OK) {
		s->seg[part] = *fresh;
		atomic_fetch_add(&rolls_made, 1u);
	}

	return st;
}

/* The apply thread, from a ROLLED note when a store runs. */
static rr_status_t op_rolled(void *ctx, rr_segment_t *sealed, rr_segment_t *fresh)
{
	RR_UNUSED(ctx);
	RR_UNUSED(sealed);
	RR_UNUSED(fresh);
	atomic_fetch_add(&rolls_taken, 1u);
	return RR_OK;
}

static rr_status_t op_start_seal(void *ctx, const rr_topic_def_t *def, uint32_t part,
                                 rr_segment_t *old, uint64_t base_offset, uint64_t below,
                                 rr_idset_t *ids)
{
	side_t *s = ctx;

	RR_UNUSED(def);

	if (s->job_count == JOBS_MAX) {
		return RR_ERR_LIMIT;
	}

	/* Closed here, not at the end: a case rolls more files than a process may hold open. */
	rr_segment_close(old);
	s->jobs[s->job_count++] = (job_t) {ids, part, base_offset, below};
	return RR_OK;
}

static rr_status_t op_drop(void *ctx, const rr_topic_def_t *def, uint64_t index)
{
	side_t *s = ctx;

	RR_UNUSED(def);
	RR_UNUSED(index);
	s->drops++;
	return RR_OK;
}

/* The files of the topic go; the handles are closed at clean. */
static rr_status_t op_drop_files(void *ctx, const rr_topic_def_t *def, uint64_t index)
{
	side_t *s = ctx;

	RR_UNUSED(def);
	RR_UNUSED(index);
	s->drop_files_before_drop += s->drops == 0 ? 1u : 0u;
	s->drop_files++;
	return RR_OK;
}

/* The blob of an extension that a topic enables. */
static rr_status_t op_blob_write(void *ctx, uint32_t topic_id, bool encrypted, const char *ext_name,
                                 const uint8_t *blob, size_t len)
{
	side_t *s = ctx;

	RR_UNUSED(topic_id);
	RR_UNUSED(encrypted);
	RR_UNUSED(ext_name);
	s->blob_len = len < sizeof(s->blob) ? len : sizeof(s->blob);
	memcpy(s->blob, blob, s->blob_len);
	atomic_fetch_add(&s->blob_writes, 1u);
	return RR_OK;
}

static rr_status_t op_blob_remove(void *ctx, uint32_t topic_id, const char *ext_name)
{
	RR_UNUSED(ctx);
	RR_UNUSED(topic_id);
	RR_UNUSED(ext_name);
	return RR_OK;
}

/* The store thread reads a PREPARE: the table is written before the entries that need it. */
static rr_status_t read_prepare(void *ctx, uint64_t index, uint8_t *out, size_t len)
{
	RR_UNUSED(ctx);

	if (index >= PREPARED_MAX || prepared[index] == NULL || prepared_len[index] != len) {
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

static rr_status_t test_save(void *ctx, const rr_meta_t *image)
{
	const rr_meta_topic_t *t = rr_meta_find_topic(image, TOPIC);
	rr_status_t st = (rr_status_t) atomic_load(&save_st);

	RR_UNUSED(ctx);
	atomic_fetch_add(&saves, 1u);
	atomic_store(&saved_on_caller, on_caller);
	rr_meta_free(&saved_image);
	rr_meta_init(&saved_image, image->group_id);
	saved_image.applied_index = image->applied_index;

	if (st == RR_OK && t != NULL) {
		st = rr_meta_set_topic(&saved_image, TOPIC, t->next_seq, t->partition_count,
		                       t->next_offsets);
	}

	if (st == RR_OK && t != NULL) {
		st = rr_meta_set_topic_active_bytes(&saved_image, TOPIC, t->active_bytes,
		                                    t->partition_count);
	}

	return st;
}

static void save_reset(rr_status_t st)
{
	with_save = true;
	atomic_store(&saves, 0u);
	atomic_store(&save_st, (int) st);
	atomic_store(&saved_on_caller, false);
	rr_meta_free(&saved_image);
	rr_meta_init(&saved_image, GROUP);
}

#ifdef RR_TEST_HOOKS
static rr_apply_t *step_apply; /* armed: the next step of its store begins a checkpoint */
static const rr_txlog_entry_t *step_entry;
static uint64_t step_index;
static rr_status_t step_begin_st;
static rr_status_t step_entry_st;
static rr_apply_t *answer_apply; /* armed: its store's next drain answer follows a begin */

/*
 * Once, between the due directives and the next entry: a checkpoint, then the entry after it. Or
 * once, before a drain is answered: a checkpoint.
 */
static void test_step(void *ctx, int where)
{
	uint32_t want = ctx == &app && where == 1 ? atomic_load(&park) : 0u;

	if (want == 1u || (want == 2u && atomic_load(&saves) != 0u)) {
		atomic_store(&park, 0u);
		atomic_store(&parked, true);

		while (atomic_load(&parked)) {
			rr_clock_sleep_ms(1);
		}
	}

	rr_apply_t *a = where == 0 ? step_apply : answer_apply;

	if (ctx != &app || a == NULL) {
		return;
	}

	if (where == 1) {
		answer_apply = NULL;
		step_begin_st = rr_apply_checkpoint_begin(a, &step_index);
		return;
	}

	step_apply = NULL;
	step_begin_st = rr_apply_checkpoint_begin(a, &step_index);
	step_entry_st = rr_apply_entry(a, step_entry);
}

/* Any thread that writes. Only the store's side fails: the reference writes every run. */
static rr_status_t test_fail(void *ctx)
{
	while (ctx == &app && atomic_load(&gate)) {
		rr_clock_sleep_ms(1);
	}

	if (ctx == &app && atomic_load(&split)) {
		if (split_role == 0) {
			split_role = atomic_fetch_add(&split_claimed, 1u) + 1u;
		}

		while (split_role != 1 && atomic_load(&hold)) {
			rr_clock_sleep_ms(1);
		}

		return split_role == 1 ? RR_ERR_NOSPACE : RR_OK;
	}

	uint32_t n = atomic_load(&fail_runs);

	while (ctx == &app && n != 0) {
		if (atomic_compare_exchange_weak(&fail_runs, &n, n - 1u)) {
			return (rr_status_t) atomic_load(&fail_st);
		}
	}

	return RR_OK;
}
#endif

static rr_topic_def_t make_def(uint32_t parts, uint64_t segment_bytes)
{
	rr_topic_def_t d;

	memset(&d, 0, sizeof(d));
	d.topic_id = TOPIC;
	d.group_id = RR_GROUP_DEFAULT_ID;
	d.partition_count = parts;
	d.max_message_bytes = RR_MESSAGE_HARD_MAX_BYTES;
	d.segment_bytes = segment_bytes;
	snprintf(d.name, sizeof(d.name), "runs");
	return d;
}

static uint8_t topic_pay[RR_TOPIC_CREATE_MAX_BYTES];

/* How new_apply starts the store of the app side. */
typedef struct mode {
	uint32_t writers;
	bool manual; /* the store and the writers */
	uint32_t ring;
	bool cold;  /* the store reads the entries that skip the ring with cold_read */
	bool clock; /* the store's clock is clock_us */
	bool late;  /* the store starts after the entry at index 1 */
} mode_t;

static rr_status_t held_clock(uint64_t *us)
{
	*us = atomic_load(&clock_us);
	return RR_OK;
}

/* The store thread, or the caller of a manual store. The entry lies COLD_HEAD bytes into buf. */
static rr_status_t cold_read(void *ctx, uint64_t index, uint8_t *buf, size_t cap, size_t *used,
                             rr_txlog_entry_t *out)
{
	RR_UNUSED(ctx);

	if (cold_hook_apply != NULL && index == cold_hook_index) {
		rr_apply_t *a = cold_hook_apply;

		cold_hook_apply = NULL;
		atomic_store(&cold_limit, cold_hook_entry.index);
		cold_hook_st = rr_apply_entry(a, &cold_hook_entry);
	}

	if (index == atomic_load(&cold_fail_index)) {
		return (rr_status_t) atomic_load(&cold_fail_st);
	}

	uint64_t from = index == atomic_load(&cold_wrong_index) ? index + 1u : index;

	if (index > atomic_load(&cold_limit) || from >= COLD_MAX || cold_log[from].payload == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	const cold_entry_t *c = &cold_log[from];

	if (COLD_HEAD + (size_t) c->len > cap) {
		*used = COLD_HEAD + (size_t) c->len;
		return RR_ERR_INVALID;
	}

	memset(buf, 0xee, COLD_HEAD);
	memcpy(buf + COLD_HEAD, c->payload, c->len);
	*out = (rr_txlog_entry_t) {.index = from,
	                           .term = 1,
	                           .kind = c->kind,
	                           .group_id =
	                               index == atomic_load(&cold_wrong_group) ? GROUP + 1u : GROUP,
	                           .payload = buf + COLD_HEAD,
	                           .payload_len = c->len};
	*used = COLD_HEAD + (size_t) c->len;
	atomic_fetch_add(&cold_reads, 1u);
	return RR_OK;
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

static int start_store(side_t *s, const mode_t *m, rr_apply_t *a)
{
	rr_apply_writers_config_t wc = {
	    .count = m->writers, .manual = m->manual, .wake = on_wake, .ctx = s};
	rr_apply_store_config_t sc = {
	    .manual = m->manual, .ring_entries = m->ring, .wake = on_wake, .ctx = s};

	if (with_save) {
		sc.save = test_save;
		sc.save_ctx = s;
	}

	if (m->cold) {
		sc.cold_read = cold_read;
	}

	if (m->clock) {
		sc.now = held_clock;
	}

#ifdef RR_TEST_HOOKS
	wc.test_fail = test_fail;
	sc.test_step = test_step;
#endif
	CHECK(rr_apply_writers_start(a, &wc) == RR_OK);
	CHECK(rr_apply_store_start(a, &sc) == RR_OK);
	CHECK(rr_apply_store_start(a, &sc) == RR_ERR_INVALID);
	return 0;
}

/*
 * An apply over side s. store: the app side, with writers and a store started after the replay,
 * before the topic is created by the entry at index 1; else the reference, inline.
 */
static int new_apply(side_t *s, uint8_t *buf, const mode_t *m, const rr_topic_def_t *d,
                     rr_apply_t **a)
{
	rr_apply_topic_ops_t ops = {.open_topic = op_open,
	                            .roll = op_roll,
	                            .rolled = op_rolled,
	                            .start_seal = op_start_seal,
	                            .drop = op_drop,
	                            .drop_files = op_drop_files,
	                            .ext_blob_write = op_blob_write,
	                            .ext_blob_remove = op_blob_remove,
	                            .ctx = s};
	rr_apply_log_ops_t log = {read_prepare, NULL};

	CHECK(rr_apply_create(0, buf, a) == RR_OK);
	rr_apply_set_topic_ops(*a, &ops);
	rr_apply_set_log_ops(*a, &log);
	rr_apply_set_ext_role(*a, GROUP, 0);

	if (m != NULL && !m->late) {
		CHECK(start_store(s, m, *a) == 0);
	}

	size_t len = 0;

	CHECK(rr_topic_create_encode(d, "", topic_pay, &len) == RR_OK);

	rr_txlog_entry_t e = entry_of(1, RR_TXLOG_TOPIC_CREATE, topic_pay, len);

	CHECK(rr_apply_entry(*a, &e) == RR_OK);
	CHECK(rr_apply_store_drain(*a) == RR_OK);

	if (m != NULL && m->late) {
		CHECK(start_store(s, m, *a) == 0);
	}

	return 0;
}

static int setup(void)
{
	clean();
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

/* Messages with keys n * MSGS_MAX + 1 on, of about size bytes. */
static void make_msgs(uint64_t n, uint32_t count, uint32_t size)
{
	memset(msgs, 0, count * sizeof(msgs[0]));

	for (uint32_t i = 0; i < count; i++) {
		uint64_t key = n * MSGS_MAX + i + 1;
		uint32_t trim = (uint32_t) (key % 61u);

		msgs[i].topic_id = TOPIC;
		message_key(key, msgs[i].rec.idem_key);
		msgs[i].rec.value = values + (key % 13u);
		msgs[i].rec.value_len = size > trim ? size - trim : 1u;

		if (key % 5 == 0) {
			msgs[i].rec.hdr_block = hdr;
			msgs[i].rec.hdr_block_len = (uint32_t) hdr_len;
		}
	}
}

/* Free the payloads that no store or queued run of a reads any more. */
static void release_written(const rr_apply_t *a)
{
	uint64_t written = rr_apply_written_index(a);

	for (uint32_t i = 0; i < KEPT_MAX; i++) {
		if (kept[i] != NULL && kept_index[i] <= written) {
			rr_free(kept[i]);
			kept[i] = NULL;
		}
	}
}

/* Wait until the payload slot of n is free: the written index of a passed its last entry. */
static int free_slot(rr_apply_t *a, uint64_t n)
{
	release_written(a);

	if (kept[n % KEPT_MAX] != NULL) {
		CHECK(rr_apply_store_drain(a) == RR_OK);
		release_written(a);
	}

	CHECK(kept[n % KEPT_MAX] == NULL);
	return 0;
}

/* Encode the messages in msgs[0 .. count) as the COMMIT at n, kept until it is written. */
static int encode_commit(rr_apply_t *a, uint64_t n, uint32_t count, rr_txlog_entry_t *e)
{
	CHECK(count <= MSGS_MAX);
	CHECK(a == NULL || free_slot(a, n) == 0);

	rr_txn_payload_t p = {1, n, 1000u * n, msgs, count};
	size_t len = 0;
	uint32_t slot = (uint32_t) (n % KEPT_MAX);

	CHECK(rr_txn_payload_encode(&p, scratch, RR_TXN_ENTRY_MAX_BYTES, &len) == RR_OK);
	rr_free(kept[slot]);
	kept[slot] = rr_alloc(RR_MEM_TXN, len);
	CHECK(kept[slot] != NULL);
	memcpy(kept[slot], scratch, len);
	kept_index[slot] = n;
	*e = entry_of(n, RR_TXLOG_COMMIT, kept[slot], len);
	return 0;
}

static int make_commit(rr_apply_t *a, uint64_t n, uint32_t count, uint32_t size,
                       rr_txlog_entry_t *e)
{
	make_msgs(n, count, size);
	return encode_commit(a, n, count, e);
}

static const uint8_t *owner_hash(void)
{
	static const char principal[] = "spiffe://example.org/store";
	static uint8_t owner[RR_PRINCIPAL_HASH_BYTES];

	if (rr_principal_hash((const uint8_t *) principal, sizeof(principal) - 1, owner) != RR_OK) {
		memset(owner, 0, sizeof(owner));
	}

	return owner;
}

/* A PREPARE entry at index n with the messages of make_msgs. */
static int make_prepare(uint64_t n, uint32_t count, uint32_t size, rr_txlog_entry_t *e)
{
	CHECK(n < PREPARED_MAX && prepared[n] == NULL);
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

	for (uint64_t off = 0; same && off < size_a; off += sizeof(cmp_a)) {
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

/* The same files at the same bases byte for byte. */
static int same_bytes(uint32_t parts, uint32_t *rolls)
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

/* The same seal jobs. */
static int same_jobs(uint32_t parts)
{
	CHECK(app.job_count == ref.job_count);

	/* Writers report rolls of different partitions in any order: compare each partition's. */
	for (uint32_t p = 0; p < parts; p++) {
		uint32_t j = 0;

		for (uint32_t i = 0; i < app.job_count; i++) {
			if (app.jobs[i].part != p) {
				continue;
			}

			while (j < ref.job_count && ref.jobs[j].part != p) {
				j++;
			}

			CHECK(j < ref.job_count && app.jobs[i].base == ref.jobs[j].base &&
			      app.jobs[i].below == ref.jobs[j].below);
			j++;
		}
	}

	return 0;
}

/* The same files at the same bases byte for byte, and the same seal jobs. */
static int same_files(uint32_t parts, uint32_t *rolls)
{
	CHECK(same_bytes(parts, rolls) == 0);
	return same_jobs(parts);
}

static uint64_t visible(const rr_apply_t *a)
{
	return atomic_load(rr_apply_topic_visible(a, TOPIC));
}

static const mode_t modes[] = {{.writers = 0, .manual = true, .ring = 8},
                               {.writers = 2, .manual = true, .ring = 8},
                               {.writers = 0, .manual = false, .ring = 8},
                               {.writers = 2, .manual = false, .ring = 8},
                               {.writers = 3, .manual = false, .ring = 0}};

#define MODE_COUNT (sizeof(modes) / sizeof(modes[0]))

/*
 * Many entries through a ring of 8, with rolls: the files and the seal jobs are the reference's,
 * and visible never runs ahead of what a reader finds.
 */
static int test_many_entries(void)
{
	for (size_t mi = 0; mi < MODE_COUNT; mi++) {
		rr_topic_def_t d = make_def(4, 32u * KB);
		rr_apply_t *r;
		rr_apply_t *w;
		rr_topic_reader_t *reader = NULL;
		uint64_t next = 1;
		uint32_t rolls = 0;
		uint64_t end = modes[mi].manual ? 2000u : 10000u;

		CHECK(setup() == 0);
		CHECK(new_apply(&ref, ref_buf, NULL, &d, &r) == 0);
		CHECK(new_apply(&app, app_buf, &modes[mi], &d, &w) == 0);
		CHECK(rr_topic_reader_open(app.dir, 4, NULL, 1, &reader) == RR_OK);

		for (uint64_t n = 2; n < end; n++) {
			rr_txlog_entry_t e;

			CHECK(make_commit(w, n, 3, 100, &e) == 0);
			CHECK(rr_apply_entry(r, &e) == RR_OK);
			CHECK(rr_apply_entry(w, &e) == RR_OK);
			CHECK(rr_apply_store_index(w) <= n && rr_apply_written_index(w) <= n);

			if (n % 97 == 0) {
				CHECK(rr_apply_store_poll(w) == RR_OK);

				uint64_t vis = visible(w);
				rr_topic_msg_t m;
				bool got = true;

				while (got) {
					CHECK(rr_topic_reader_next(reader, vis, &m, &got) == RR_OK);
					CHECK(!got || m.topic_seq == next++);
				}
			}
		}

		CHECK(rr_apply_store_drain(w) == RR_OK);
		CHECK(rr_apply_store_index(w) == end - 1u && rr_apply_written_index(w) == end - 1u);
		CHECK(visible(w) == visible(r) && visible(w) == 1u + 3u * (end - 2u));
		rr_topic_reader_close(reader);
		rr_apply_destroy(r);
		rr_apply_destroy(w);
		CHECK(same_files(4, &rolls) == 0);
		CHECK(rolls > 0);
		clean();
	}

	return 0;
}

/*
 * Duplicates at the first, a middle and the last message, and in an entry of 66 messages whose
 * verdict has a heap bitmap: the store drops what the decide half dropped.
 */
static int test_duplicates(void)
{
	for (size_t mi = 0; mi < MODE_COUNT; mi++) {
		rr_topic_def_t d = make_def(4, 64u * MB);
		rr_apply_t *r;
		rr_apply_t *w;
		uint32_t rolls = 0;
		rr_txn_msg_t first[66];

		CHECK(setup() == 0);
		CHECK(new_apply(&ref, ref_buf, NULL, &d, &r) == 0);
		CHECK(new_apply(&app, app_buf, &modes[mi], &d, &w) == 0);
		make_msgs(2, 66, 100);
		memcpy(first, msgs, sizeof(first));

		for (uint64_t n = 2; n < 40; n++) {
			rr_txlog_entry_t e;
			uint32_t count = n % 3 == 0 ? 66u : 10u;

			make_msgs(n, count, 100);

			if (n > 2) {
				msgs[0].rec.idem_key[0] = first[0].rec.idem_key[0];
				memcpy(msgs[0].rec.idem_key, first[0].rec.idem_key, RR_IDEM_KEY_BYTES);
				memcpy(msgs[count / 2].rec.idem_key, first[1 + n % 60].rec.idem_key,
				       RR_IDEM_KEY_BYTES);
				memcpy(msgs[count - 1].rec.idem_key, first[65].rec.idem_key, RR_IDEM_KEY_BYTES);
			}

			CHECK(encode_commit(w, n, count, &e) == 0);
			CHECK(rr_apply_entry(r, &e) == RR_OK);
			CHECK(rr_apply_entry(w, &e) == RR_OK);
		}

		CHECK(rr_apply_store_drain(w) == RR_OK);
		CHECK(visible(w) == visible(r));
		rr_apply_destroy(r);
		rr_apply_destroy(w);
		CHECK(same_files(4, &rolls) == 0);
		clean();
	}

	return 0;
}

/*
 * A drop with runs queued: the decide half's drop runs at once, drop_files once the writers passed
 * the entry, and a later COMMIT that names the topic stores nothing.
 */
static int test_drop(void)
{
	for (size_t mi = 0; mi < MODE_COUNT; mi++) {
		rr_topic_def_t d = make_def(4, 64u * MB);
		rr_apply_t *w;
		rr_txlog_entry_t e;
		rr_drop_t drop = {.topic_id = TOPIC};
		uint8_t pay[RR_DROP_PAYLOAD_MAX_BYTES];
		size_t len = 0;

		CHECK(setup() == 0);
		CHECK(new_apply(&app, app_buf, &modes[mi], &d, &w) == 0);
		CHECK(make_commit(w, 2, 50, KB, &e) == 0);
		CHECK(rr_apply_entry(w, &e) == RR_OK);
		snprintf(drop.name, sizeof(drop.name), "%s", d.name);
		CHECK(rr_drop_encode(&drop, pay, &len) == RR_OK);
		e = entry_of(3, RR_TXLOG_TOPIC_DROP, pay, len);
		CHECK(rr_apply_entry(w, &e) == RR_OK);
		CHECK(app.drops == 1 && rr_apply_topic_count(w) == 0);

		/* The manual writers have not written entry 2: its files stay. */
		if (modes[mi].manual && modes[mi].writers > 0) {
			CHECK(rr_apply_store_poll(w) == RR_OK);
			CHECK(app.drop_files == 0 && rr_apply_written_index(w) < 2);
		}

		CHECK(make_commit(w, 4, 10, KB, &e) == 0);
		CHECK(rr_apply_entry(w, &e) == RR_OK);
		CHECK(rr_apply_store_drain(w) == RR_OK);
		CHECK(app.drop_files == 1 && app.drop_files_before_drop == 0);
		CHECK(rr_apply_store_index(w) == 4 && rr_apply_written_index(w) == 4);
		rr_apply_destroy(w);
		clean();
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

static int apply_range(rr_apply_t *r, rr_apply_t *w, uint64_t first, uint64_t end)
{
	for (uint64_t n = first; n < end; n++) {
		rr_txlog_entry_t e;

		CHECK(make_commit(w, n, 40, KB, &e) == 0);
		CHECK(r == NULL || rr_apply_entry(r, &e) == RR_OK);
		CHECK(rr_apply_entry(w, &e) == RR_OK);
	}

	return 0;
}

/*
 * A checkpoint begun at 10 while the store is behind holds the offsets and sizes of entry 10,
 * also with 5 more entries decided before the store gets to it; an abandoned one is freed once.
 */
static int test_checkpoint(void)
{
	for (size_t mi = 0; mi < MODE_COUNT; mi++) {
		rr_topic_def_t d = make_def(4, 128u * KB);
		rr_apply_t *r;
		rr_apply_t *w;
		rr_meta_t mr;
		rr_meta_t mw;
		uint64_t index = 0;
		bool ready = false;
		rr_mem_stats_t before;
		rr_mem_stats_t after;

		CHECK(setup() == 0);
		CHECK(new_apply(&ref, ref_buf, NULL, &d, &r) == 0);
		CHECK(new_apply(&app, app_buf, &modes[mi], &d, &w) == 0);
		CHECK(apply_range(r, w, 2, 11) == 0);
		rr_meta_init(&mr, GROUP);
		rr_meta_init(&mw, GROUP);
		CHECK(rr_apply_checkpoint(r, &mr) == RR_OK && mr.applied_index == 10);

		/* The manual store is at 9 here: the ring of 8 made the push of 10 store up to it. */
		CHECK(!modes[mi].manual || rr_apply_store_index(w) == 9);
		CHECK(rr_apply_checkpoint_begin(w, &index) == RR_OK && index == 10);
		CHECK(apply_range(NULL, w, 11, 16) == 0);
		CHECK(rr_apply_store_drain(w) == RR_OK);
		CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_OK && ready);
		CHECK(rr_apply_checkpoint_finish(w, &mw) == RR_OK);
		CHECK(same_checkpoint(&mr, &mw, 4) == 0);
		rr_mem_get_stats(RR_MEM_TXN, &before);
		CHECK(rr_apply_checkpoint_begin(w, &index) == RR_OK && index == 15);
		rr_apply_checkpoint_abandon(w);
		CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_ERR_INVALID);
		CHECK(rr_apply_store_drain(w) == RR_OK);
		rr_mem_get_stats(RR_MEM_TXN, &after);
		CHECK(after.used_bytes == before.used_bytes);
		CHECK(rr_apply_checkpoint(w, &mw) == RR_OK && mw.applied_index == 15);
		rr_meta_free(&mr);
		rr_meta_free(&mw);
		rr_apply_destroy(r);
		rr_apply_destroy(w);
		clean();
	}

	return 0;
}

/*
 * A checkpoint begun at 10 with the store behind and 5 entries after it is saved once, by the
 * store, before the drain returns: the image holds entry 10, and finish hands it over. With manual
 * writers nothing is handed over before the drain.
 */
static int test_checkpoint_saved_on_the_store(void)
{
	for (size_t mi = 0; mi < MODE_COUNT; mi++) {
		rr_topic_def_t d = make_def(4, 128u * KB);
		rr_apply_t *r;
		rr_apply_t *w;
		rr_meta_t mr;
		rr_meta_t mw;
		uint64_t index = 0;
		bool ready = false;

		CHECK(setup() == 0);
		save_reset(RR_OK);
		CHECK(new_apply(&ref, ref_buf, NULL, &d, &r) == 0);
		CHECK(new_apply(&app, app_buf, &modes[mi], &d, &w) == 0);
		CHECK(apply_range(r, w, 2, 11) == 0);
		rr_meta_init(&mr, GROUP);
		rr_meta_init(&mw, GROUP);
		CHECK(rr_apply_checkpoint(r, &mr) == RR_OK && mr.applied_index == 10);
		CHECK(rr_apply_checkpoint_begin(w, &index) == RR_OK && index == 10);
		CHECK(apply_range(NULL, w, 11, 16) == 0);

		if (modes[mi].manual && modes[mi].writers > 0) {
			CHECK(rr_apply_checkpoint_finish(w, &mw) == RR_ERR_INVALID);
			CHECK(mw.applied_index == 0 && mw.topic_count == 0 && atomic_load(&saves) == 0u);
		}

		CHECK(rr_apply_store_drain(w) == RR_OK);
		CHECK(atomic_load(&saves) == 1u);
		CHECK(atomic_load(&saved_on_caller) == modes[mi].manual);
		CHECK(same_checkpoint(&mr, &saved_image, 4) == 0);
		CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_OK && ready);
		CHECK(rr_apply_checkpoint_finish(w, &mw) == RR_OK);
		CHECK(same_checkpoint(&mr, &mw, 4) == 0);
		CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_ERR_INVALID);
		CHECK(atomic_load(&saves) == 1u);
		rr_meta_free(&mr);
		rr_meta_free(&mw);
		rr_apply_destroy(r);
		rr_apply_destroy(w);
		clean();
	}

	with_save = false;
	return 0;
}

/* With manual writers the SYNC is out after the poll and nothing is saved until they synced. */
static int test_checkpoint_save_waits_for_the_sync(void)
{
	rr_topic_def_t d = make_def(4, 128u * KB);
	rr_apply_t *w;
	uint64_t index = 0;
	bool ready = true;

	CHECK(setup() == 0);
	save_reset(RR_OK);
	CHECK(new_apply(&app, app_buf, &modes[1], &d, &w) == 0);
	CHECK(apply_range(NULL, w, 2, 6) == 0);
	CHECK(rr_apply_checkpoint_begin(w, &index) == RR_OK && index == 5);
	CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_OK && !ready);
	CHECK(rr_apply_store_index(w) == 5 && atomic_load(&saves) == 0u);
	CHECK(rr_apply_store_drain(w) == RR_OK);
	CHECK(atomic_load(&saves) == 1u && saved_image.applied_index == 5);
	CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_OK && ready);
	rr_apply_destroy(w);
	clean();
	with_save = false;
	return 0;
}

/*
 * A failed save fails the checkpoint: poll and finish return it and m is untouched. The store goes
 * on, and the next checkpoint is saved. A store that failed saves nothing.
 */
static int test_checkpoint_save_fails(void)
{
	for (size_t mi = 0; mi < MODE_COUNT; mi++) {
		rr_topic_def_t d = make_def(4, 128u * KB);
		rr_apply_t *w;
		rr_meta_t mw;
		uint64_t index = 0;
		bool ready = true;

		CHECK(setup() == 0);
		save_reset(RR_ERR_IO);
		CHECK(new_apply(&app, app_buf, &modes[mi], &d, &w) == 0);
		CHECK(apply_range(NULL, w, 2, 6) == 0);
		rr_meta_init(&mw, GROUP);
		CHECK(rr_apply_checkpoint_begin(w, &index) == RR_OK && index == 5);
		CHECK(rr_apply_store_drain(w) == RR_OK && atomic_load(&saves) == 1u);
		CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_ERR_IO && !ready);
		CHECK(rr_apply_checkpoint_finish(w, &mw) == RR_ERR_IO);
		CHECK(mw.applied_index == 0 && mw.topic_count == 0);
		atomic_store(&save_st, (int) RR_OK);
		CHECK(apply_range(NULL, w, 6, 9) == 0);
		CHECK(rr_apply_store_drain(w) == RR_OK && rr_apply_store_index(w) == 8);
		CHECK(rr_apply_checkpoint(w, &mw) == RR_OK && mw.applied_index == 8);
		CHECK(atomic_load(&saves) == 2u && saved_image.applied_index == 8);
		rr_meta_free(&mw);
		rr_apply_destroy(w);
		clean();
	}

#ifdef RR_TEST_HOOKS
	/* A run below the checkpoint fails and its writer syncs after it: nothing is saved. */
	{
		rr_topic_def_t d = make_def(4, 128u * KB);
		rr_apply_t *w;
		uint64_t index = 0;
		bool ready = true;

		CHECK(setup() == 0);
		save_reset(RR_OK);
		CHECK(new_apply(&app, app_buf, &modes[1], &d, &w) == 0);
		CHECK(apply_range(NULL, w, 2, 6) == 0);
		CHECK(rr_apply_store_drain(w) == RR_OK);
		atomic_store(&fail_st, (int) RR_ERR_IO);
		atomic_store(&fail_runs, 1u);
		CHECK(apply_range(NULL, w, 6, 7) == 0);
		CHECK(rr_apply_checkpoint_begin(w, &index) == RR_OK && index == 6);
		CHECK(rr_apply_store_drain(w) == RR_ERR_IO);
		CHECK(atomic_load(&fail_runs) == 0u && atomic_load(&saves) == 0u);
		CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_ERR_IO && !ready);
		rr_apply_destroy(w);
		clean();
	}
#endif

	with_save = false;
	return 0;
}

/*
 * An abandoned checkpoint that the store holds may still be saved; it is never handed over and is
 * freed once. A begin over one whose SYNC is out replaces it: only the new one is saved.
 */
static int test_checkpoint_abandoned_while_saving(void)
{
	rr_topic_def_t d = make_def(4, 128u * KB);
	rr_apply_t *w;
	uint64_t index = 0;
	bool ready = true;
	rr_mem_stats_t before;
	rr_mem_stats_t after;

	CHECK(setup() == 0);
	save_reset(RR_OK);
	CHECK(new_apply(&app, app_buf, &modes[1], &d, &w) == 0);
	CHECK(apply_range(NULL, w, 2, 6) == 0);
	CHECK(rr_apply_store_drain(w) == RR_OK);
	release_written(w);
	rr_mem_get_stats(RR_MEM_TXN, &before);
	CHECK(rr_apply_checkpoint_begin(w, &index) == RR_OK && index == 5);
	rr_apply_checkpoint_abandon(w);
	CHECK(rr_apply_store_drain(w) == RR_OK);
	CHECK(atomic_load(&saves) == 1u && saved_image.applied_index == 5);
	CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_ERR_INVALID);
	rr_mem_get_stats(RR_MEM_TXN, &after);
	CHECK(after.used_bytes == before.used_bytes);

	CHECK(rr_apply_checkpoint_begin(w, &index) == RR_OK && index == 5);
	CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_OK && !ready);

	/* NOOP entries move the index with no memory that stays. */
	for (uint64_t n = 6; n < 8; n++) {
		rr_txlog_entry_t e = entry_of(n, RR_TXLOG_NOOP, NULL, 0);

		CHECK(rr_apply_entry(w, &e) == RR_OK);
	}

	CHECK(rr_apply_checkpoint_begin(w, &index) == RR_OK && index == 7);
	CHECK(rr_apply_store_drain(w) == RR_OK);
	CHECK(atomic_load(&saves) == 2u && saved_image.applied_index == 7);
	CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_OK && ready);
	rr_apply_checkpoint_abandon(w);
	CHECK(rr_apply_store_drain(w) == RR_OK);
	rr_mem_get_stats(RR_MEM_TXN, &after);
	CHECK(after.used_bytes == before.used_bytes);
	rr_apply_destroy(w);
	clean();
	with_save = false;
	return 0;
}

/*
 * A stop with a checkpoint pending stores every entry first: the checkpoint is saved once. A stop
 * while a stalled writer holds the SYNC saves nothing and the checkpoint is not in; once the writer
 * retries, a writers drain takes its ack and saves on the caller.
 */
static int test_checkpoint_stop_pending(void)
{
	for (size_t mi = 0; mi < MODE_COUNT; mi++) {
		rr_topic_def_t d = make_def(4, 128u * KB);
		rr_apply_t *w;
		rr_meta_t mw;
		uint64_t index = 0;
		bool ready = false;

		CHECK(setup() == 0);
		save_reset(RR_OK);
		CHECK(new_apply(&app, app_buf, &modes[mi], &d, &w) == 0);
		CHECK(apply_range(NULL, w, 2, 11) == 0);
		CHECK(rr_apply_checkpoint_begin(w, &index) == RR_OK && index == 10);
		CHECK(apply_range(NULL, w, 11, 13) == 0);
		rr_apply_store_stop(w);
		CHECK(atomic_load(&saves) == 1u && saved_image.applied_index == 10);
		CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_OK && ready);
		rr_meta_init(&mw, GROUP);
		CHECK(rr_apply_checkpoint_finish(w, &mw) == RR_OK && mw.applied_index == 10);
		CHECK(atomic_load(&saves) == 1u);
		rr_meta_free(&mw);
		rr_apply_destroy(w);
		clean();
	}

#ifdef RR_TEST_HOOKS
	/* A stalled writer holds the SYNC: nothing is saved until it retries and a drain takes it. */
	{
		rr_topic_def_t d = make_def(1, 64u * MB);
		rr_apply_t *w;
		rr_meta_t mw;
		uint64_t index = 0;
		bool ready = true;

		CHECK(setup() == 0);
		save_reset(RR_OK);
		CHECK(new_apply(&app, app_buf, &modes[3], &d, &w) == 0);
		atomic_store(&fail_st, (int) RR_ERR_NOSPACE);
		atomic_store(&fail_runs, 1000000u);
		CHECK(apply_range(NULL, w, 2, 5) == 0);

		for (int i = 0; i < 5000 && rr_apply_store_index(w) < 4u; i++) {
			rr_clock_sleep_ms(1);
		}

		CHECK(rr_apply_checkpoint_begin(w, &index) == RR_OK && index == 4);
		rr_apply_store_stop(w);
		CHECK(atomic_load(&saves) == 0u);
		CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_OK && !ready);
		atomic_store(&fail_runs, 0u);

		/* A stalled writer answers a drain with its status until its retry is due. */
		rr_status_t st = RR_ERR_NOSPACE;

		for (int i = 0; i < 500 && st == RR_ERR_NOSPACE; i++) {
			st = rr_apply_writers_drain(w);
			rr_clock_sleep_ms(st == RR_OK ? 0 : 10);
		}

		CHECK(st == RR_OK);
		CHECK(atomic_load(&saves) == 1u && atomic_load(&saved_on_caller));
		CHECK(saved_image.applied_index == 4);
		CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_OK && ready);
		rr_meta_init(&mw, GROUP);
		CHECK(rr_apply_checkpoint_finish(w, &mw) == RR_OK && mw.applied_index == 4);
		rr_meta_free(&mw);
		rr_apply_destroy(w);
		clean();
	}
#endif

	with_save = false;
	return 0;
}

/*
 * COMMIT decisions over 3 partitions read their PREPARE on the store into one buffer that their
 * runs share: the files are the reference's and every buffer is freed once, after the last run.
 */
static int test_decisions(void)
{
	static uint8_t dec[PREPARED_MAX][RR_TXN_DECISION_BYTES];

	for (size_t mi = 0; mi < MODE_COUNT; mi++) {
		rr_topic_def_t d = make_def(3, 64u * MB);
		rr_apply_t *r;
		rr_apply_t *w;
		uint32_t rolls = 0;
		rr_mem_stats_t before;
		rr_mem_stats_t after;

		CHECK(setup() == 0);
		rr_mem_get_stats(RR_MEM_TXN, &before);
		CHECK(new_apply(&ref, ref_buf, NULL, &d, &r) == 0);
		CHECK(new_apply(&app, app_buf, &modes[mi], &d, &w) == 0);

		for (uint64_t n = 2; n < 6; n++) {
			rr_txlog_entry_t e;

			CHECK(make_prepare(n, 300, 200u * (8u - (uint32_t) n), &e) == 0);
			CHECK(rr_apply_entry(r, &e) == RR_OK);
			CHECK(rr_apply_entry(w, &e) == RR_OK);
		}

		for (uint64_t n = 6; n < 10; n++) {
			rr_txn_decision_encode(dec[n], 1, n - 4u, 1000u * n, n - 4u);

			rr_txlog_entry_t e = entry_of(n, RR_TXLOG_COMMIT, dec[n], RR_TXN_DECISION_BYTES);

			CHECK(rr_apply_entry(r, &e) == RR_OK);
			CHECK(rr_apply_entry(w, &e) == RR_OK);
		}

		CHECK(rr_apply_store_drain(w) == RR_OK);
		CHECK(visible(w) == 1201 && visible(r) == 1201);
		rr_apply_destroy(r);
		rr_apply_destroy(w);
		CHECK(same_files(3, &rolls) == 0);
		free_kept();
		rr_mem_get_stats(RR_MEM_TXN, &after);
		CHECK(after.used_bytes == before.used_bytes);
		clean();
	}

	return 0;
}

/*
 * Every partition rolls at each entry, with no poll: the store fills the notes ring and waits for
 * the apply thread, which takes them at the drain. Nothing is lost; a stop stores what is queued.
 */
static int test_notes_full_and_stop(void)
{
	for (size_t mi = 2; mi < MODE_COUNT; mi++) {
		mode_t m = modes[mi];
		rr_topic_def_t d = make_def(PARTS_MAX, 4u * KB);
		rr_apply_t *r;
		rr_apply_t *w;
		uint32_t rolls = 0;

		m.ring = 64;
		CHECK(setup() == 0);
		CHECK(new_apply(&ref, ref_buf, NULL, &d, &r) == 0);
		CHECK(new_apply(&app, app_buf, &m, &d, &w) == 0);

		for (uint64_t n = 2; n < 42; n++) {
			rr_txlog_entry_t e;

			CHECK(make_commit(NULL, n, 512, 512, &e) == 0);
			CHECK(rr_apply_entry(r, &e) == RR_OK);
			CHECK(rr_apply_entry(w, &e) == RR_OK);
		}

		rr_apply_store_stop(w);
		CHECK(rr_apply_store_index(w) == 41 && visible(w) == visible(r));
		rr_apply_destroy(r);
		rr_apply_destroy(w);
		CHECK(same_files(PARTS_MAX, &rolls) == 0);
		CHECK(rolls > 1024u);
		clean();
	}

	return 0;
}

/*
 * A burst the store thread is busy with from its first entry to its last: the apply thread never
 * waits on it, so each hand-over (entry, directive, note, payload) rests on its atomic alone.
 */
static int burst(const mode_t *m, uint32_t parts, uint64_t segment_bytes, uint32_t count,
                 uint32_t size)
{
	static rr_txlog_entry_t es[KEPT_MAX];
	rr_topic_def_t d = make_def(parts, segment_bytes);
	rr_apply_t *r;
	rr_apply_t *w;
	uint32_t rolls = 0;
	uint32_t room = m->ring == 0 ? KEPT_MAX : m->ring;
	rr_txn_msg_t first;

	CHECK(setup() == 0);
	CHECK(new_apply(&ref, ref_buf, NULL, &d, &r) == 0);
	CHECK(new_apply(&app, app_buf, m, &d, &w) == 0);
	make_msgs(2, 1, size);
	first = msgs[0];

	/* Each entry repeats one message of entry 2: a verdict directive goes with it. */
	for (uint64_t n = 2; n < 50; n++) {
		make_msgs(n, count, size);

		if (n > 2) {
			memcpy(msgs[1].rec.idem_key, first.rec.idem_key, RR_IDEM_KEY_BYTES);
		}

		CHECK(encode_commit(NULL, n, count, &es[n]) == 0);
		CHECK(rr_apply_entry(r, &es[n]) == RR_OK);
	}

	for (uint64_t n = 2; n < 50; n++) {
		/* The push that takes the slot of the last entry stored: the ring is full after it. */
		while (n - rr_apply_store_index(w) > room) {
			CHECK(rr_apply_store_poll(w) == RR_OK);
		}

		CHECK(rr_apply_entry(w, &es[n]) == RR_OK);
	}

	while (rr_apply_written_index(w) < 49) {
		CHECK(rr_apply_store_poll(w) == RR_OK);
		release_written(w);
	}

	CHECK(rr_apply_store_drain(w) == RR_OK);
	CHECK(rr_apply_store_index(w) == 49 && visible(w) == visible(r));
	rr_apply_destroy(r);
	rr_apply_destroy(w);
	CHECK(same_files(parts, &rolls) == 0);
	CHECK(rolls >= parts);
	clean();
	return 0;
}

/* Bursts through a ring that wraps, and one whose rolls wrap the notes ring. */
static int test_bursts(void)
{
	static const mode_t wrap0 = {.writers = 0, .manual = false, .ring = 8};
	static const mode_t wrap2 = {.writers = 2, .manual = false, .ring = 8};
	static const mode_t wide0 = {.writers = 0, .manual = false, .ring = 0};
	static const mode_t wide3 = {.writers = 3, .manual = false, .ring = 0};

	CHECK(burst(&wrap0, 4, 32u * KB, 40, KB) == 0);
	CHECK(burst(&wrap2, 4, 32u * KB, 40, KB) == 0);
	CHECK(burst(&wide0, PARTS_MAX, 4u * KB, 512, 512) == 0);
	CHECK(burst(&wide3, PARTS_MAX, 4u * KB, 512, 512) == 0);
	return 0;
}

/* With manual writers held, the written index stays below the entries their runs read. */
static int test_written_follows_the_runs(void)
{
	rr_topic_def_t d = make_def(4, 64u * MB);
	rr_apply_t *w;
	rr_txlog_entry_t e;

	CHECK(setup() == 0);
	CHECK(new_apply(&app, app_buf, &modes[1], &d, &w) == 0);
	CHECK(make_commit(w, 2, 50, KB, &e) == 0);
	CHECK(rr_apply_entry(w, &e) == RR_OK);
	CHECK(rr_apply_store_poll(w) == RR_OK);
	CHECK(rr_apply_store_index(w) == 2 && rr_apply_written_index(w) == 1 && visible(w) == 1);
	CHECK(rr_apply_writers_poll(w) == RR_ERR_INVALID &&
	      rr_apply_writers_drain(w) == RR_ERR_INVALID);
	CHECK(rr_apply_store_drain(w) == RR_OK);
	CHECK(rr_apply_written_index(w) == 2 && visible(w) == 51);
	rr_apply_destroy(w);
	clean();
	return 0;
}

#ifdef RR_TEST_HOOKS
/*
 * A checkpoint begun at 10 and entry 11, both queued after the store ran its due directives and
 * before it takes the next entry: the checkpoint holds the offsets and sizes of entry 10.
 */
static int test_checkpoint_before_the_next_entry(void)
{
	for (size_t mi = 0; mi < MODE_COUNT; mi++) {
		if (!modes[mi].manual) {
			continue;
		}

		rr_topic_def_t d = make_def(4, 128u * KB);
		rr_apply_t *r;
		rr_apply_t *w;
		rr_meta_t mr;
		rr_meta_t mw;
		rr_txlog_entry_t e;
		bool ready = false;

		CHECK(setup() == 0);
		CHECK(new_apply(&ref, ref_buf, NULL, &d, &r) == 0);
		CHECK(new_apply(&app, app_buf, &modes[mi], &d, &w) == 0);
		CHECK(apply_range(r, w, 2, 11) == 0);
		rr_meta_init(&mr, GROUP);
		rr_meta_init(&mw, GROUP);
		CHECK(rr_apply_checkpoint(r, &mr) == RR_OK && mr.applied_index == 10);
		CHECK(rr_apply_store_drain(w) == RR_OK && rr_apply_store_index(w) == 10);
		CHECK(make_commit(w, 11, 40, KB, &e) == 0);
		step_entry = &e;
		step_index = 0;
		step_begin_st = RR_ERR_INVALID;
		step_entry_st = RR_ERR_INVALID;
		step_apply = w;
		CHECK(rr_apply_store_poll(w) == RR_OK);
		CHECK(step_apply == NULL && step_begin_st == RR_OK && step_index == 10);
		CHECK(step_entry_st == RR_OK);
		CHECK(rr_apply_store_drain(w) == RR_OK);
		CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_OK && ready);
		CHECK(rr_apply_checkpoint_finish(w, &mw) == RR_OK);
		CHECK(same_checkpoint(&mr, &mw, 4) == 0);
		CHECK(rr_apply_store_index(w) == 11);
		rr_meta_free(&mr);
		rr_meta_free(&mw);
		rr_apply_destroy(r);
		rr_apply_destroy(w);
		clean();
	}

	return 0;
}

/* A checkpoint begun just before the store answers a drain is saved before that drain returns. */
static int test_checkpoint_drain_order(void)
{
	rr_topic_def_t d = make_def(4, 128u * KB);
	rr_apply_t *w;
	bool ready = false;

	CHECK(setup() == 0);
	save_reset(RR_OK);
	CHECK(new_apply(&app, app_buf, &modes[1], &d, &w) == 0);
	CHECK(apply_range(NULL, w, 2, 6) == 0);
	step_index = 0;
	step_begin_st = RR_ERR_INVALID;
	answer_apply = w;
	CHECK(rr_apply_store_drain(w) == RR_OK);
	CHECK(answer_apply == NULL && step_begin_st == RR_OK && step_index == 5);
	CHECK(atomic_load(&saves) == 1u && saved_image.applied_index == 5);
	CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_OK && ready);
	rr_apply_destroy(w);
	clean();
	with_save = false;
	return 0;
}

/* The store of the app side waits in its step hook. False after 10 s. */
static bool store_parked(void)
{
	for (uint32_t ms = 0; ms < 10000u && !atomic_load(&parked); ms++) {
		rr_clock_sleep_ms(1);
	}

	return atomic_load(&parked);
}

/*
 * A store thread whose writers end the runs and the SYNC of a checkpoint while it waits: once the
 * checkpoint is ready for the caller, the written index covers it.
 */
static int test_checkpoint_ready_is_written(void)
{
	/* One writer takes its queued runs and the SYNC in one pass, then wakes the store once. */
	static const mode_t m = {.writers = 1, .manual = false, .ring = 8};
	rr_topic_def_t d = make_def(4, 128u * KB);
	rr_apply_t *w;
	uint64_t index = 0;
	bool ready = false;

	CHECK(setup() == 0);
	save_reset(RR_OK);
	CHECK(new_apply(&app, app_buf, &m, &d, &w) == 0);
	atomic_store(&gate, true);
	atomic_store(&park, 1u);
	CHECK(apply_range(NULL, w, 2, 3) == 0);
	CHECK(store_parked());

	/* Decided while the store waits: its next step stores them all and posts the SYNC. */
	CHECK(apply_range(NULL, w, 3, 7) == 0);
	CHECK(rr_apply_checkpoint_begin(w, &index) == RR_OK && index == 6);
	atomic_store(&park, 1u);
	atomic_store(&parked, false);
	CHECK(store_parked());
	CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_OK && !ready);
	CHECK(rr_apply_written_index(w) == 1);
	atomic_store(&park, 2u);
	atomic_store(&parked, false);
	atomic_store(&gate, false);
	CHECK(store_parked());
	CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_OK && ready);
	CHECK(rr_apply_written_index(w) >= index);
	atomic_store(&parked, false);
	CHECK(rr_apply_store_drain(w) == RR_OK);
	CHECK(atomic_load(&saves) == 1u && saved_image.applied_index == 6);
	rr_apply_destroy(w);
	clean();
	with_save = false;
	return 0;
}

/* A run that fails stops the store: poll returns it, the next entry is refused, visible stays. */
static int test_store_failure(void)
{
	for (size_t mi = 0; mi < MODE_COUNT; mi++) {
		rr_topic_def_t d = make_def(2, 64u * MB);
		rr_apply_t *w;
		rr_txlog_entry_t e;

		CHECK(setup() == 0);
		CHECK(new_apply(&app, app_buf, &modes[mi], &d, &w) == 0);
		CHECK(make_commit(w, 2, 20, KB, &e) == 0);
		CHECK(rr_apply_entry(w, &e) == RR_OK);
		CHECK(rr_apply_store_drain(w) == RR_OK && visible(w) == 21);
		atomic_store(&fail_st, (int) RR_ERR_IO);
		atomic_store(&fail_runs, 1u);
		CHECK(make_commit(w, 3, 20, KB, &e) == 0);
		CHECK(rr_apply_entry(w, &e) == RR_OK);
		CHECK(rr_apply_store_drain(w) == RR_ERR_IO);
		CHECK(rr_apply_store_poll(w) == RR_ERR_IO && visible(w) == 21);
		CHECK(make_commit(NULL, 4, 20, KB, &e) == 0);
		CHECK(rr_apply_entry(w, &e) == RR_ERR_IO);
		atomic_store(&fail_runs, 0u);
		rr_apply_destroy(w);
		clean();
	}

	return 0;
}

static _Atomic uint32_t errors;
static _Atomic uint32_t gave_up_infos;

static void count_lines(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	RR_UNUSED(ctx);
	RR_UNUSED(len);

	if (level == RR_LOG_ERROR) {
		atomic_fetch_add(&errors, 1u);
	} else if (level == RR_LOG_INFO && strstr(line, "2 decided entries not stored") != NULL) {
		atomic_fetch_add(&gave_up_infos, 1u);
	}
}

static uint64_t now_us(void)
{
	uint64_t us = 0;

	return rr_clock_monotonic_us(&us) == RR_OK ? us : 0;
}

/*
 * A store waiting on a stalled writer whose ring is full answers a drain with the stall status, in
 * about the retry interval, and stays in its entry. A stop gives that entry up, which is not a
 * failure: the entries from it on are not stored, and the next start stores them from the log.
 */
static int stall_drain_and_stop(void)
{
	for (size_t mi = 0; mi < MODE_COUNT; mi++) {
		if (modes[mi].manual || modes[mi].writers == 0) {
			continue;
		}

		rr_topic_def_t d = make_def(1, 64u * MB);
		rr_apply_t *w;
		rr_txlog_entry_t e;

		CHECK(setup() == 0);
		CHECK(new_apply(&app, app_buf, &modes[mi], &d, &w) == 0);
		atomic_store(&fail_st, (int) RR_ERR_NOSPACE);
		atomic_store(&fail_runs, 1000000u);

		/* The writer's ring holds 8 of these: the store waits in the entry at 10. */
		for (uint64_t n = 2; n < 12; n++) {
			CHECK(make_commit(w, n, MSGS_MAX, 16, &e) == 0);
			CHECK(rr_apply_entry(w, &e) == RR_OK);
		}

		for (int i = 0; i < 5000 && rr_apply_store_index(w) < 9u; i++) {
			rr_clock_sleep_ms(1);
		}

		rr_clock_sleep_ms(20);
		CHECK(rr_apply_store_index(w) == 9u);

		uint64_t start = now_us();

		CHECK(rr_apply_store_drain(w) == RR_ERR_NOSPACE);
		CHECK(now_us() - start < 3000000u && rr_apply_store_index(w) == 9u);
		CHECK(rr_apply_written_index(w) == 1u && visible(w) == 1u);

		atomic_store(&errors, 0u);
		atomic_store(&gave_up_infos, 0u);
		rr_log_level_t level = rr_log_get_level();

		rr_log_set_level(RR_LOG_INFO);
		rr_log_set_sink(count_lines, NULL);
		start = now_us();
		rr_apply_store_stop(w);
		rr_log_set_sink(NULL, NULL);
		rr_log_set_level(level);
		CHECK(now_us() - start < 3000000u);
		CHECK(atomic_load(&errors) == 0u && atomic_load(&gave_up_infos) == 1u);
		atomic_store(&fail_runs, 0u);
		rr_apply_destroy(w);
		clean();
	}

	return 0;
}

/* The COMMIT at n: even messages of size bytes on each even partition of parts, odd on the rest. */
static int split_commit(rr_apply_t *a, uint64_t n, uint32_t parts, uint32_t even, uint32_t odd,
                        uint32_t size, rr_txlog_entry_t *e)
{
	static uint64_t key = 1;
	uint32_t count = 0;

	for (uint32_t p = 0; p < parts; p++) {
		uint32_t per = p % 2u == 0 ? even : odd;

		for (uint32_t i = 0; i < per; i++, count++) {
			CHECK(count < MSGS_MAX);
			memset(&msgs[count], 0, sizeof(msgs[count]));

			do {
				message_key(key++, msgs[count].rec.idem_key);
			} while (rr_partition_for(msgs[count].rec.idem_key, parts) != p);

			msgs[count].topic_id = TOPIC;
			msgs[count].rec.value = values;
			msgs[count].rec.value_len = size;
		}
	}

	return encode_commit(a, n, count, e);
}

/*
 * A store that gives up on a stalled writer at a stop takes the other writer's reports, more
 * rolls than the notes ring of 1,024 holds: it takes the notes in itself, as the Raft thread
 * waits in the join.
 */
static int test_stop_takes_notes(void)
{
	rr_topic_def_t d = make_def(64, 4u * KB);
	rr_apply_t *w;
	rr_txlog_entry_t e;

	CHECK(setup() == 0);
	CHECK(new_apply(&app, app_buf, &modes[3], &d, &w) == 0);
	atomic_store(&split_claimed, 0u);
	atomic_store(&hold, true);
	atomic_store(&split, true);

	/* Partition 0 alone first: its writer, the one of all even partitions, stalls. */
	CHECK(split_commit(w, 2, 64, 16, 0, 1100, &e) == 0);
	CHECK(rr_apply_entry(w, &e) == RR_OK);

	for (int i = 0; i < 5000 && atomic_load(&split_claimed) == 0u; i++) {
		rr_clock_sleep_ms(1);
	}

	CHECK(atomic_load(&split_claimed) == 1u);

	/* The stalled writer's ring is full at entry 66; the store ring holds the rest. */
	for (uint64_t n = 3; n <= 70; n++) {
		CHECK(split_commit(w, n, 64, 16, 4, 1100, &e) == 0);
		CHECK(rr_apply_entry(w, &e) == RR_OK);
	}

	CHECK(rr_apply_store_drain(w) == RR_ERR_NOSPACE);
	CHECK(rr_apply_written_index(w) == 1u);

	/*
	 * The held writer rolls a file at every run; the waiting store takes none of its reports. The
	 * fixed ring sizes give it the same runs each time: 1,984 rolls, measured.
	 */
	const uint32_t held_rolls = 1984u;
	uint32_t base = atomic_load(&rolls_made);
	uint32_t taken = atomic_load(&rolls_taken);

	atomic_store(&hold, false);

	for (int i = 0; i < 6000 && atomic_load(&rolls_made) - base < held_rolls; i++) {
		rr_clock_sleep_ms(5);
	}

	/* A late roll past the count shows here; a slow runner only waits longer above. */
	rr_clock_sleep_ms(200);

	uint32_t seen = atomic_load(&rolls_made);

	CHECK(seen - base == held_rolls);
	CHECK(atomic_load(&rolls_taken) == taken);
	rr_apply_store_stop(w);
	CHECK(atomic_load(&rolls_taken) - taken == seen - base);
	atomic_store(&split, false);
	rr_apply_destroy(w);
	clean();
	return 0;
}

static int test_stall_drain_and_stop(void)
{
	int failed = stall_drain_and_stop();

	atomic_store(&fail_runs, 0u);
	rr_log_set_sink(NULL, NULL);
	return failed;
}
#endif

/* Keep a copy of e's payload as the log holds it: e points at the copy from here on. */
static int cold_keep(rr_txlog_entry_t *e)
{
	CHECK(e->index < COLD_MAX && cold_log[e->index].payload == NULL);

	uint8_t *copy = rr_alloc(RR_MEM_MISC, e->payload_len > 0 ? e->payload_len : 1u);

	CHECK(copy != NULL);

	if (e->payload_len > 0) {
		memcpy(copy, e->payload, e->payload_len);
	}

	cold_log[e->index] = (cold_entry_t) {copy, e->payload_len, e->kind};
	e->payload = copy;
	return 0;
}

/* The COMMIT at n of the messages in msgs[0 .. count), in the log. */
static int cold_encode(uint64_t n, uint32_t count, rr_txlog_entry_t *e)
{
	rr_txn_payload_t p = {1, n, 1000u * n, msgs, count};
	size_t len = 0;

	CHECK(rr_txn_payload_encode(&p, scratch, RR_TXN_ENTRY_MAX_BYTES, &len) == RR_OK);
	*e = entry_of(n, RR_TXLOG_COMMIT, scratch, len);
	return cold_keep(e);
}

static int cold_commit(uint64_t n, uint32_t count, uint32_t size, rr_txlog_entry_t *e)
{
	make_msgs(n, count, size);
	return cold_encode(n, count, e);
}

/* Decide e, which is in the log, on the reference (NULL for none) and on w. */
static int cold_apply(rr_apply_t *r, rr_apply_t *w, const rr_txlog_entry_t *e, bool may_keep,
                      bool *in_ring)
{
	atomic_store(&cold_limit, e->index);
	CHECK(r == NULL || rr_apply_entry(r, e) == RR_OK);
	CHECK(rr_apply_entry_keep(w, e, may_keep, in_ring) == RR_OK);
	return 0;
}

/* Commits of count messages at first to end - 1, decided with no store step in between. */
static int cold_range(rr_apply_t *r, rr_apply_t *w, uint64_t first, uint64_t end, uint32_t count,
                      uint32_t size)
{
	for (uint64_t n = first; n < end; n++) {
		rr_txlog_entry_t e;
		bool in_ring = false;

		CHECK(cold_commit(n, count, size, &e) == 0);
		CHECK(cold_apply(r, w, &e, true, &in_ring) == 0);
	}

	return 0;
}

static rr_apply_store_stats_t stats_of(const rr_apply_t *a)
{
	rr_apply_store_stats_t st;

	rr_apply_store_stats(a, &st);
	return st;
}

static const mode_t cold_modes[] = {{.writers = 0, .manual = true, .ring = 4, .cold = true},
                                    {.writers = 2, .manual = true, .ring = 4, .cold = true}};

#define COLD_MODE_COUNT (sizeof(cold_modes) / sizeof(cold_modes[0]))

/*
 * 20 entries decided with no store step through a ring of 4: 4 go through the ring, 16 skip it and
 * are read from the log, and the files are the reference's. Once the store has caught up the next
 * entry goes through the ring again, unless the caller may not keep it.
 */
static int test_skip_and_catch_up(void)
{
	for (size_t mi = 0; mi < COLD_MODE_COUNT; mi++) {
		rr_topic_def_t d = make_def(4, 8u * KB);
		rr_apply_t *r;
		rr_apply_t *w;
		rr_txlog_entry_t e;
		uint32_t rolls = 0;
		bool in_ring = false;

		CHECK(setup() == 0);
		CHECK(new_apply(&ref, ref_buf, NULL, &d, &r) == 0);
		CHECK(new_apply(&app, app_buf, &cold_modes[mi], &d, &w) == 0);

		for (uint64_t n = 2; n < 22; n++) {
			CHECK(cold_commit(n, 5, KB, &e) == 0);
			CHECK(cold_apply(r, w, &e, true, &in_ring) == 0);
			CHECK(in_ring == (n < 6));
		}

		CHECK(rr_apply_store_index(w) == 1 && stats_of(w).cold_entries == 0);
		CHECK(rr_apply_store_drain(w) == RR_OK);
		CHECK(rr_apply_store_index(w) == 21 && rr_apply_written_index(w) == 21);
		CHECK(stats_of(w).cold_entries == 16 && stats_of(w).cold_episodes == 1);
		CHECK(atomic_load(&cold_reads) == 16 && visible(w) == visible(r));

		CHECK(cold_commit(22, 5, 300, &e) == 0);
		CHECK(cold_apply(r, w, &e, true, &in_ring) == 0 && in_ring);
		CHECK(rr_apply_store_drain(w) == RR_OK && stats_of(w).cold_entries == 16);

		/* Room in the ring, but the caller will not keep the entry. */
		CHECK(cold_commit(23, 5, 300, &e) == 0);
		CHECK(cold_apply(r, w, &e, false, &in_ring) == 0 && !in_ring);
		CHECK(rr_apply_store_drain(w) == RR_OK);
		CHECK(stats_of(w).cold_entries == 17 && stats_of(w).cold_episodes == 2);
		CHECK(visible(w) == visible(r) && visible(w) == 1u + 5u * 22u);
		rr_apply_destroy(r);
		rr_apply_destroy(w);
		CHECK(same_files(4, &rolls) == 0);
		CHECK(rolls > 0);
		clean();
	}

	return 0;
}

/*
 * After a skip an entry stays out of the ring while the store is behind, also once slots are free:
 * the entry decided when the store is at 5 of 7, with room for it, is read from the log.
 */
static int test_cold_hysteresis(void)
{
	for (size_t mi = 0; mi < COLD_MODE_COUNT; mi++) {
		rr_topic_def_t d = make_def(4, 64u * MB);
		rr_apply_t *r;
		rr_apply_t *w;
		uint32_t rolls = 0;

		CHECK(setup() == 0);
		CHECK(new_apply(&ref, ref_buf, NULL, &d, &r) == 0);
		CHECK(new_apply(&app, app_buf, &cold_modes[mi], &d, &w) == 0);
		CHECK(cold_range(r, w, 2, 8, 5, 300) == 0);
		CHECK(cold_commit(8, 5, 300, &cold_hook_entry) == 0);
		CHECK(rr_apply_entry(r, &cold_hook_entry) == RR_OK);
		cold_hook_index = 6;
		cold_hook_st = RR_ERR_IO;
		cold_hook_apply = w;
		CHECK(rr_apply_store_drain(w) == RR_OK);
		CHECK(cold_hook_apply == NULL && cold_hook_st == RR_OK);
		CHECK(rr_apply_store_index(w) == 8 && stats_of(w).cold_entries == 3);
		CHECK(visible(w) == visible(r));
		rr_apply_destroy(r);
		rr_apply_destroy(w);
		CHECK(same_files(4, &rolls) == 0);
		clean();
	}

	return 0;
}

static int second_same(void)
{
	char pa[256];
	char pb[256];
	rr_file_t fa;
	rr_file_t fb;
	uint64_t size_a = 0;
	uint64_t size_b = 0;
	size_t na = 0;
	size_t nb = 0;

	snprintf(pa, sizeof(pa), "%s/second.prt", app.dir);
	snprintf(pb, sizeof(pb), "%s/second.prt", ref.dir);
	CHECK(rr_file_open(pa, RR_FILE_READ, &fa) == RR_OK);
	CHECK(rr_file_open(pb, RR_FILE_READ, &fb) == RR_OK);

	int same = rr_file_size(&fa, &size_a) == RR_OK && rr_file_size(&fb, &size_b) == RR_OK &&
	           size_a == size_b && size_a > 0 && size_a <= sizeof(cmp_a) &&
	           rr_file_pread(&fa, cmp_a, sizeof(cmp_a), 0, &na) == RR_OK &&
	           rr_file_pread(&fb, cmp_b, sizeof(cmp_b), 0, &nb) == RR_OK && na == nb &&
	           memcmp(cmp_a, cmp_b, na) == 0;

	rr_file_close(&fa);
	rr_file_close(&fb);
	CHECK(same);
	return 0;
}

/*
 * Every kind of entry inside the skipped range leaves what the reference has: duplicates with an
 * inline and a heap bitmap, a decision whose PREPARE went through the ring, a NOOP, a DETACH, a
 * second topic and a commit to it, an ALTER that makes the next commits roll, and, in a second
 * range, a drop.
 */
static int test_cold_kinds(void)
{
	static uint8_t dec[RR_TXN_DECISION_BYTES];
	static uint8_t pay[RR_TOPIC_CREATE_MAX_BYTES];

	for (size_t mi = 0; mi < COLD_MODE_COUNT; mi++) {
		rr_topic_def_t d = make_def(4, 64u * MB);
		rr_topic_def_t d2 = make_def(1, 64u * MB);
		rr_apply_t *r;
		rr_apply_t *w;
		rr_txlog_entry_t e;
		rr_txn_msg_t first[66];
		rr_detach_t cut = {.topic_id = TOPIC, .first_seq = 3, .part_count = 4};
		rr_alter_t alter = {.topic_id = TOPIC,
		                    .expected_version = 1,
		                    .mask = RR_ALTER_SEGMENT,
		                    .segment_bytes = 32u * KB};
		rr_drop_t drop = {.topic_id = TOPIC};
		static const uint8_t blob[3] = {4, 5, 6};
		static uint8_t ext_pay[RR_EXT_HEAD_BYTES + RR_TOPIC_NAME_MAX + 256];
		rr_ext_change_t ext;
		rr_topic_def_t got;
		uint32_t rolls = 0;
		size_t len = 0;
		bool in_ring = false;

		CHECK(setup() == 0);
		CHECK(new_apply(&ref, ref_buf, NULL, &d, &r) == 0);
		CHECK(new_apply(&app, app_buf, &cold_modes[mi], &d, &w) == 0);

		make_msgs(2, 66, 100);
		memcpy(first, msgs, sizeof(first));
		CHECK(cold_encode(2, 66, &e) == 0 && cold_apply(r, w, &e, true, &in_ring) == 0);
		CHECK(cold_commit(3, 10, 100, &e) == 0 && cold_apply(r, w, &e, true, &in_ring) == 0);
		CHECK(make_prepare(4, 30, 500, &e) == 0);
		CHECK(cold_keep(&e) == 0 && cold_apply(r, w, &e, true, &in_ring) == 0);
		CHECK(cold_commit(5, 10, 100, &e) == 0 && cold_apply(r, w, &e, true, &in_ring) == 0 &&
		      in_ring);

		/* From here on the ring of 4 is full. A heap bitmap: 66 messages, three known. */
		make_msgs(6, 66, 100);
		memcpy(msgs[0].rec.idem_key, first[0].rec.idem_key, RR_IDEM_KEY_BYTES);
		memcpy(msgs[33].rec.idem_key, first[7].rec.idem_key, RR_IDEM_KEY_BYTES);
		memcpy(msgs[65].rec.idem_key, first[65].rec.idem_key, RR_IDEM_KEY_BYTES);
		CHECK(cold_encode(6, 66, &e) == 0 && cold_apply(r, w, &e, true, &in_ring) == 0 && !in_ring);

		make_msgs(7, 10, 100);
		memcpy(msgs[9].rec.idem_key, first[9].rec.idem_key, RR_IDEM_KEY_BYTES);
		CHECK(cold_encode(7, 10, &e) == 0 && cold_apply(r, w, &e, true, &in_ring) == 0);

		rr_txn_decision_encode(dec, 1, 4, 8000, 4);
		e = entry_of(8, RR_TXLOG_COMMIT, dec, RR_TXN_DECISION_BYTES);
		CHECK(cold_keep(&e) == 0 && cold_apply(r, w, &e, true, &in_ring) == 0);

		e = entry_of(9, RR_TXLOG_NOOP, NULL, 0);
		CHECK(cold_keep(&e) == 0 && cold_apply(r, w, &e, true, &in_ring) == 0);

		cut.floors[0] = 2;
		CHECK(rr_detach_encode(&cut, pay, &len) == RR_OK);
		e = entry_of(10, RR_TXLOG_DETACH, pay, len);
		CHECK(cold_keep(&e) == 0 && cold_apply(r, w, &e, true, &in_ring) == 0);

		d2.topic_id = TOPIC2;
		snprintf(d2.name, sizeof(d2.name), "second");
		CHECK(rr_topic_create_encode(&d2, "", pay, &len) == RR_OK);
		e = entry_of(11, RR_TXLOG_TOPIC_CREATE, pay, len);
		CHECK(cold_keep(&e) == 0 && cold_apply(r, w, &e, true, &in_ring) == 0);
		CHECK(rr_apply_topic_count(w) == 2);

		make_msgs(12, 5, 300);

		for (uint32_t i = 0; i < 5; i++) {
			msgs[i].topic_id = TOPIC2;
		}

		CHECK(cold_encode(12, 5, &e) == 0 && cold_apply(r, w, &e, true, &in_ring) == 0);

		snprintf(alter.name, sizeof(alter.name), "%s", d.name);
		CHECK(rr_alter_encode(&alter, pay, &len) == RR_OK);
		e = entry_of(13, RR_TXLOG_TOPIC_ALTER, pay, len);
		CHECK(cold_keep(&e) == 0 && cold_apply(r, w, &e, true, &in_ring) == 0);

		/* The topic enables an extension, with a blob. */
		memset(&ext, 0, sizeof(ext));
		ext.topic_id = TOPIC;
		ext.expected_version = 1;
		snprintf(ext.topic_name, sizeof(ext.topic_name), "%s", d.name);
		snprintf(ext.rows[0].ext.name, sizeof(ext.rows[0].ext.name), "other");
		ext.rows[0].blob = blob;
		ext.rows[0].blob_len = sizeof(blob);
		ext.count = 1;
		CHECK(rr_ext_change_size(&ext) <= sizeof(ext_pay));
		CHECK(rr_ext_change_encode(&ext, ext_pay, &len) == RR_OK);
		e = entry_of(14, RR_TXLOG_TOPIC_EXT, ext_pay, len);
		CHECK(cold_keep(&e) == 0 && cold_apply(r, w, &e, true, &in_ring) == 0 && !in_ring);
		CHECK(cold_range(r, w, 15, 18, 40, KB) == 0);

		CHECK(rr_apply_store_index(w) == 1);
		CHECK(rr_apply_store_drain(w) == RR_OK);
		CHECK(rr_apply_store_index(w) == 17 && stats_of(w).cold_entries == 12);
		CHECK(rr_apply_topic_def(r, TOPIC, &got) == RR_OK && got.ext_count == 1);
		CHECK(rr_apply_topic_def(w, TOPIC, &got) == RR_OK && got.ext_count == 1);
		CHECK(got.ext_version == 2);
		CHECK(strcmp(got.exts[0].name, "other") == 0);
		CHECK(atomic_load(&ref.blob_writes) == 1 && atomic_load(&app.blob_writes) == 1);
		CHECK(app.blob_len == sizeof(blob) && memcmp(app.blob, blob, sizeof(blob)) == 0);
		CHECK(visible(w) == visible(r) && same_jobs(4) == 0);

		/* A second skipped range with the drop in it: the store forgets the topic in its turn. */
		CHECK(cold_commit(18, 10, 100, &e) == 0);
		CHECK(cold_apply(r, w, &e, false, &in_ring) == 0 && !in_ring);
		snprintf(drop.name, sizeof(drop.name), "%s", d.name);
		CHECK(rr_drop_encode(&drop, pay, &len) == RR_OK);
		e = entry_of(19, RR_TXLOG_TOPIC_DROP, pay, len);
		CHECK(cold_keep(&e) == 0 && cold_apply(r, w, &e, true, &in_ring) == 0 && !in_ring);
		CHECK(cold_commit(20, 10, 100, &e) == 0 && cold_apply(r, w, &e, true, &in_ring) == 0);
		CHECK(app.drops == 1 && app.drop_files == 0);
		CHECK(rr_apply_store_drain(w) == RR_OK);
		CHECK(rr_apply_store_index(w) == 20 && stats_of(w).cold_entries == 15);
		CHECK(rr_apply_topic_count(w) == 1 && rr_apply_topic_count(r) == 1);
		CHECK(atomic_load(rr_apply_topic_visible(w, TOPIC2)) == 6 &&
		      atomic_load(rr_apply_topic_visible(r, TOPIC2)) == 6);
		CHECK(app.drop_files == 1);
		rr_apply_destroy(r);
		rr_apply_destroy(w);
		CHECK(same_bytes(4, &rolls) == 0 && rolls > 0);
		CHECK(second_same() == 0);
		clean();
	}

	return 0;
}

/* A checkpoint begun at an entry that skipped the ring holds the offsets and sizes of that entry.
 */
static int test_cold_checkpoint(void)
{
	for (size_t mi = 0; mi < COLD_MODE_COUNT; mi++) {
		rr_topic_def_t d = make_def(4, 128u * KB);
		rr_apply_t *r;
		rr_apply_t *w;
		rr_meta_t mr;
		rr_meta_t mw;
		uint64_t index = 0;
		bool ready = false;

		CHECK(setup() == 0);
		CHECK(new_apply(&ref, ref_buf, NULL, &d, &r) == 0);
		CHECK(new_apply(&app, app_buf, &cold_modes[mi], &d, &w) == 0);
		CHECK(cold_range(r, w, 2, 10, 40, KB) == 0);
		rr_meta_init(&mr, GROUP);
		rr_meta_init(&mw, GROUP);
		CHECK(rr_apply_checkpoint(r, &mr) == RR_OK && mr.applied_index == 9);
		CHECK(rr_apply_store_index(w) == 1);
		CHECK(rr_apply_checkpoint_begin(w, &index) == RR_OK && index == 9);
		CHECK(cold_range(r, w, 10, 13, 40, KB) == 0);
		CHECK(rr_apply_store_drain(w) == RR_OK && stats_of(w).cold_entries == 7);
		CHECK(rr_apply_checkpoint_poll(w, &ready) == RR_OK && ready);
		CHECK(rr_apply_checkpoint_finish(w, &mw) == RR_OK && mw.applied_index == 9);
		CHECK(same_checkpoint(&mr, &mw, 4) == 0);
		rr_meta_free(&mr);
		rr_meta_free(&mw);
		rr_apply_destroy(r);
		rr_apply_destroy(w);
		clean();
	}

	return 0;
}

/*
 * Manual store and writers, polls only: entries of 64 KB fill both cold buffers, whose runs the
 * writers have not written, so the store reads no further and the written index stands. A drain
 * writes them, and the rest follows.
 */
static int test_cold_buffers_wait_for_written(void)
{
	rr_topic_def_t d = make_def(2, 64u * MB);
	rr_apply_t *r;
	rr_apply_t *w;
	uint32_t rolls = 0;

	CHECK(setup() == 0);
	CHECK(new_apply(&ref, ref_buf, NULL, &d, &r) == 0);
	CHECK(new_apply(&app, app_buf, &cold_modes[1], &d, &w) == 0);
	CHECK(cold_range(r, w, 2, 192, 1, 64u * KB) == 0);
	CHECK(rr_apply_store_poll(w) == RR_OK);

	uint32_t read = atomic_load(&cold_reads);

	/* Two buffers of 4 MB hold about 125 of the 186 entries that skipped the ring. */
	CHECK(read >= 100 && read < 186);
	CHECK(rr_apply_store_index(w) == 5u + read && rr_apply_written_index(w) == 1);
	CHECK(rr_apply_store_poll(w) == RR_OK && rr_apply_store_poll(w) == RR_OK);
	CHECK(atomic_load(&cold_reads) == read && rr_apply_written_index(w) == 1);
	CHECK(rr_apply_store_drain(w) == RR_OK);
	CHECK(atomic_load(&cold_reads) == 186 && rr_apply_store_index(w) == 191);
	CHECK(rr_apply_written_index(w) == 191 && visible(w) == visible(r));
	rr_apply_destroy(r);
	rr_apply_destroy(w);
	CHECK(same_files(2, &rolls) == 0);
	clean();
	return 0;
}

/* An entry larger than a cold buffer grows it, up to the largest entry there is. */
static int test_cold_large_entry(void)
{
	rr_topic_def_t d = make_def(1, 64u * MB);
	rr_apply_t *r;
	rr_apply_t *w;
	rr_txlog_entry_t e;
	uint32_t rolls = 0;
	uint32_t most = (RR_TXN_ENTRY_MAX_BYTES - 64u * KB) / RR_MESSAGE_HARD_MAX_BYTES;
	bool in_ring = false;
	rr_mem_stats_t before;
	rr_mem_stats_t after;

	CHECK(setup() == 0);
	CHECK(new_apply(&ref, ref_buf, NULL, &d, &r) == 0);
	CHECK(new_apply(&app, app_buf, &cold_modes[0], &d, &w) == 0);
	rr_mem_get_stats(RR_MEM_TXN, &before);
	CHECK(cold_range(r, w, 2, 6, 5, 300) == 0);
	CHECK(cold_commit(6, 6, MB, &e) == 0 && cold_apply(r, w, &e, true, &in_ring) == 0 && !in_ring);
	CHECK(e.payload_len > 4u * MB);
	CHECK(cold_commit(7, most, RR_MESSAGE_HARD_MAX_BYTES, &e) == 0);
	CHECK(e.payload_len > RR_TXN_ENTRY_MAX_BYTES / 8u * 7u);
	CHECK(cold_apply(r, w, &e, true, &in_ring) == 0);
	CHECK(cold_commit(8, 5, 300, &e) == 0 && cold_apply(r, w, &e, true, &in_ring) == 0);
	CHECK(rr_apply_store_drain(w) == RR_OK);
	CHECK(rr_apply_store_index(w) == 8 && stats_of(w).cold_entries == 3);
	CHECK(visible(w) == visible(r));

	/* The store has caught up and all is written: the buffers are gone. */
	rr_mem_get_stats(RR_MEM_TXN, &after);
	CHECK(after.used_bytes < before.used_bytes + MB);
	rr_apply_destroy(r);
	rr_apply_destroy(w);
	CHECK(same_files(1, &rolls) == 0);
	clean();
	return 0;
}

/*
 * A cold read that fails, or that gives another entry than the one asked for, fails the store with
 * that status: nothing after the entry is stored and the apply refuses the next one.
 */
static int test_cold_read_fails(void)
{
	static const struct {
		rr_status_t read; /* what the read returns, RR_OK for a wrong entry */
		int wrong;        /* 1: the entry after the one asked for, 2: another group's */
		rr_status_t st;
	} rows[] = {{RR_ERR_NOT_FOUND, 0, RR_ERR_NOT_FOUND},
	            {RR_ERR_CORRUPT, 0, RR_ERR_CORRUPT},
	            {RR_ERR_IO, 0, RR_ERR_IO},
	            {RR_ERR_CRYPTO, 0, RR_ERR_CRYPTO},
	            {RR_OK, 1, RR_ERR_CORRUPT},
	            {RR_OK, 2, RR_ERR_CORRUPT}};

	for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
		rr_topic_def_t d = make_def(2, 64u * MB);
		rr_apply_t *w;
		rr_txlog_entry_t e;

		CHECK(setup() == 0);
		CHECK(new_apply(&app, app_buf, &cold_modes[i % COLD_MODE_COUNT], &d, &w) == 0);
		CHECK(cold_range(NULL, w, 2, 10, 5, 300) == 0);
		atomic_store(&cold_fail_st, (int) rows[i].read);
		atomic_store(&cold_fail_index, rows[i].read != RR_OK ? 7u : 0u);
		atomic_store(&cold_wrong_index, rows[i].wrong == 1 ? 7u : 0u);
		atomic_store(&cold_wrong_group, rows[i].wrong == 2 ? 7u : 0u);
		CHECK(rr_apply_store_drain(w) == rows[i].st);
		CHECK(rr_apply_store_index(w) == 6 && rr_apply_store_poll(w) == rows[i].st);
		CHECK(cold_commit(10, 5, 300, &e) == 0);
		CHECK(rr_apply_entry(w, &e) == RR_ERR_IO);
		rr_apply_destroy(w);
		clean();
	}

	return 0;
}

static _Atomic uint32_t nomem_errors;
static _Atomic uint32_t nomem_infos;
static _Atomic uint32_t behind_lines;
static _Atomic uint32_t caught_up_lines;
static _Atomic uint32_t left_lines;
static _Atomic uint32_t behind_episodes; /* the episodes of the last behind line */

static void cold_lines(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	const char *at = strstr(line, "episodes = ");

	RR_UNUSED(ctx);
	RR_UNUSED(len);

	if (level == RR_LOG_ERROR && strstr(line, "has no memory for an entry") != NULL) {
		atomic_fetch_add(&nomem_errors, 1u);
	} else if (level == RR_LOG_INFO && strstr(line, "has memory again") != NULL) {
		atomic_fetch_add(&nomem_infos, 1u);
	} else if (level == RR_LOG_INFO && strstr(line, "is behind: entries are stored") != NULL) {
		atomic_fetch_add(&behind_lines, 1u);
		atomic_store(&behind_episodes, at != NULL ? (uint32_t) strtoul(at + 11, NULL, 10) : 0u);
	} else if (level == RR_LOG_INFO && strstr(line, "of a group caught up") != NULL) {
		atomic_fetch_add(&caught_up_lines, 1u);
	} else if (level == RR_LOG_INFO && strstr(line, "decided entries not stored") != NULL) {
		atomic_fetch_add(&left_lines, 1u);
	}
}

static rr_log_level_t lines_level;

static void lines_begin(void)
{
	atomic_store(&nomem_errors, 0u);
	atomic_store(&nomem_infos, 0u);
	atomic_store(&behind_lines, 0u);
	atomic_store(&caught_up_lines, 0u);
	atomic_store(&left_lines, 0u);
	atomic_store(&behind_episodes, 0u);
	lines_level = rr_log_get_level();
	rr_log_set_level(RR_LOG_INFO);
	rr_log_set_sink(cold_lines, NULL);
}

static void lines_end(void)
{
	rr_log_set_sink(NULL, NULL);
	rr_log_set_level(lines_level);
}

/*
 * No memory for a cold buffer is not a failure: the store says so, a drain is answered with
 * RR_ERR_NOMEM, and once memory is back the store reads on and says that too.
 */
static int cold_nomem(void)
{
	rr_topic_def_t d = make_def(2, 64u * MB);
	rr_apply_t *r;
	rr_apply_t *w;
	uint32_t rolls = 0;
	rr_mem_stats_t m;

	CHECK(setup() == 0);
	CHECK(new_apply(&ref, ref_buf, NULL, &d, &r) == 0);
	CHECK(new_apply(&app, app_buf, &cold_modes[0], &d, &w) == 0);
	CHECK(cold_range(r, w, 2, 10, 5, 300) == 0);
	rr_mem_get_stats(RR_MEM_TXN, &m);
	rr_mem_set_tag_limit(RR_MEM_TXN, m.used_bytes + MB);
	lines_begin();
	CHECK(rr_apply_store_drain(w) == RR_ERR_NOMEM);
	CHECK(rr_apply_store_index(w) == 5 && atomic_load(&nomem_errors) == 1);
	CHECK(rr_apply_store_drain(w) == RR_ERR_NOMEM && atomic_load(&nomem_infos) == 0);
	rr_mem_set_tag_limit(RR_MEM_TXN, 0);
	CHECK(rr_apply_store_drain(w) == RR_OK);
	CHECK(rr_apply_store_index(w) == 9 && atomic_load(&nomem_infos) == 1);
	lines_end();
	CHECK(visible(w) == visible(r));
	rr_apply_destroy(r);
	rr_apply_destroy(w);
	CHECK(same_files(2, &rolls) == 0);
	clean();
	return 0;
}

static int test_cold_nomem(void)
{
	int failed = cold_nomem();

	rr_mem_set_tag_limit(RR_MEM_TXN, 0);
	lines_end();
	return failed;
}

/*
 * Without a cold read nothing skips the ring: a push that finds it full waits for the store, also
 * when the caller would rather not keep the entry, and the entry is in_ring.
 */
static int test_push_waits_without_cold_read(void)
{
	static const mode_t m = {.writers = 0, .manual = true, .ring = 4};
	rr_topic_def_t d = make_def(2, 64u * MB);
	rr_apply_t *r;
	rr_apply_t *w;
	uint32_t rolls = 0;

	CHECK(setup() == 0);
	CHECK(new_apply(&ref, ref_buf, NULL, &d, &r) == 0);
	CHECK(new_apply(&app, app_buf, &m, &d, &w) == 0);

	for (uint64_t n = 2; n < 12; n++) {
		rr_txlog_entry_t e;
		bool in_ring = false;

		CHECK(cold_commit(n, 5, 300, &e) == 0);
		CHECK(cold_apply(r, w, &e, false, &in_ring) == 0 && in_ring);
		CHECK(rr_apply_store_index(w) + 4u >= n);
	}

	CHECK(rr_apply_store_drain(w) == RR_OK && rr_apply_store_index(w) == 11);
	CHECK(stats_of(w).cold_entries == 0 && atomic_load(&cold_reads) == 0);
	CHECK(visible(w) == visible(r));
	rr_apply_destroy(r);
	rr_apply_destroy(w);
	CHECK(same_files(2, &rolls) == 0);
	clean();
	return 0;
}

/*
 * A store thread behind a ring of 2: bursts decided faster than it stores mix entries from the
 * ring and from the log, and every message is stored once, in order. After a drain the next entry
 * goes through the ring again.
 */
static int test_cold_threads(void)
{
	static const mode_t tm[] = {{.writers = 0, .manual = false, .ring = 2, .cold = true},
	                            {.writers = 2, .manual = false, .ring = 2, .cold = true}};
	static rr_txlog_entry_t burst_e[150];

	for (size_t mi = 0; mi < sizeof(tm) / sizeof(tm[0]); mi++) {
		rr_topic_def_t d = make_def(4, 32u * KB);
		rr_apply_t *r;
		rr_apply_t *w;
		rr_txlog_entry_t e;
		uint32_t rolls = 0;
		uint64_t n = 2;
		bool in_ring = false;

		CHECK(setup() == 0);
		CHECK(new_apply(&ref, ref_buf, NULL, &d, &r) == 0);
		CHECK(new_apply(&app, app_buf, &tm[mi], &d, &w) == 0);

		for (uint32_t b = 0; b < 5; b++) {
			for (uint32_t i = 0; i < 150; i++) {
				CHECK(cold_commit(n + i, 3, 200, &burst_e[i]) == 0);
				CHECK(rr_apply_entry(r, &burst_e[i]) == RR_OK);
			}

			/* One entry the caller will not keep: every burst has a skip, whatever the timing. */
			for (uint32_t i = 0; i < 150; i++) {
				CHECK(cold_apply(NULL, w, &burst_e[i], i != 75, &in_ring) == 0);
			}

			n += 150;
			CHECK(rr_apply_store_drain(w) == RR_OK);
			CHECK(rr_apply_store_index(w) == n - 1u && rr_apply_written_index(w) == n - 1u);
			CHECK(visible(w) == visible(r));
			CHECK(stats_of(w).cold_episodes >= b + 1u);
		}

		uint64_t cold = stats_of(w).cold_entries;

		CHECK(cold >= 5 && stats_of(w).cold_episodes >= 2);
		CHECK(cold_commit(n, 3, 200, &e) == 0 && cold_apply(r, w, &e, true, &in_ring) == 0 &&
		      in_ring);
		CHECK(rr_apply_store_drain(w) == RR_OK && stats_of(w).cold_entries == cold);
		rr_apply_destroy(r);
		rr_apply_destroy(w);
		CHECK(same_files(4, &rolls) == 0 && rolls > 0);
		clean();
	}

	return 0;
}

typedef int (*role_fn)(int arg);

static int role_call(const rr_dl_t *dl, const char *name, int arg)
{
	rr_dl_fn_t fn = NULL;

	return rr_dl_sym(dl, name, &fn) == RR_OK ? ((role_fn) fn)(arg) : -1000;
}

/*
 * The first entry after the store's start skips the ring under a role the store was never told:
 * the file its run rolls is reported under that role. A role that changes inside the skipped
 * range is that of the rolls from its entry on.
 */
static int cold_role(const rr_dl_t *dl)
{
	static const mode_t m = {.writers = 0, .manual = true, .ring = 4, .cold = true, .late = true};
	rr_topic_def_t d = make_def(1, 32u * KB);
	rr_apply_t *w;
	rr_txlog_entry_t e;
	bool in_ring = false;

	CHECK(setup() == 0);
	CHECK(new_apply(&app, app_buf, &m, &d, &w) == 0);
	CHECK(role_call(dl, "rr_test_ext_role_group", (int) GROUP) == 0);
	rr_apply_set_ext_role(w, GROUP, RR_EXT_ROLE_LEADER);
	CHECK(cold_commit(2, 40, KB, &e) == 0 && cold_apply(NULL, w, &e, false, &in_ring) == 0 &&
	      !in_ring);
	CHECK(cold_commit(3, 40, KB, &e) == 0 && cold_apply(NULL, w, &e, true, &in_ring) == 0 &&
	      !in_ring);
	rr_apply_set_ext_role(w, GROUP, RR_EXT_ROLE_FOLLOWER);
	CHECK(cold_range(NULL, w, 4, 6, 40, KB) == 0);
	CHECK(rr_apply_store_drain(w) == RR_OK && stats_of(w).cold_entries == 4);
	CHECK(role_call(dl, "rr_test_ext_role_count", 0) == 0);
	CHECK(role_call(dl, "rr_test_ext_role_count", 1) == 1);
	CHECK(role_call(dl, "rr_test_ext_role_count", 2) == 2);
	rr_apply_destroy(w);
	clean();
	return 0;
}

static int test_cold_role(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t spec = {.path = EXT_GOOD};
	rr_dl_t dl;

	CHECK(rr_dl_open(EXT_GOOD, &dl) == RR_OK);

	if (rr_ext_load(&spec, 1, NULL, &m) != RR_OK) {
		rr_dl_close(&dl);
		CHECK(false);
	}

	int failed = cold_role(&dl);

	rr_ext_unload(m);
	rr_dl_close(&dl);
	return failed;
}

static const mode_t clock_mode = {
    .writers = 0, .manual = true, .ring = 4, .cold = true, .clock = true};

/* One entry that skips the ring: a skip begins with it when the store has caught up. */
static int cold_episode(rr_apply_t *w, uint64_t n)
{
	rr_txlog_entry_t e;
	bool in_ring = true;

	CHECK(cold_commit(n, 2, 100, &e) == 0 && cold_apply(NULL, w, &e, false, &in_ring) == 0 &&
	      !in_ring);
	return 0;
}

/*
 * 50 skips with a drain after each inside one second print one behind line; the next one, a
 * second later, counts the 49 that were not printed and itself.
 */
static int cold_log_limited(void)
{
	rr_topic_def_t d = make_def(2, 64u * MB);
	rr_apply_t *w;

	CHECK(setup() == 0);
	atomic_store(&clock_us, 5000000u);
	CHECK(new_apply(&app, app_buf, &clock_mode, &d, &w) == 0);
	lines_begin();

	for (uint64_t n = 2; n < 52; n++) {
		CHECK(cold_episode(w, n) == 0 && rr_apply_store_drain(w) == RR_OK);
	}

	CHECK(atomic_load(&behind_lines) == 1 && atomic_load(&behind_episodes) == 1);
	CHECK(atomic_load(&caught_up_lines) == 0 && stats_of(w).cold_episodes == 50);
	atomic_fetch_add(&clock_us, 1000000u);
	CHECK(cold_episode(w, 52) == 0);
	CHECK(atomic_load(&behind_lines) == 2 && atomic_load(&behind_episodes) == 50);
	lines_end();
	rr_apply_destroy(w);
	clean();
	return 0;
}

static int test_cold_log_limited(void)
{
	int failed = cold_log_limited();

	lines_end();
	return failed;
}

/*
 * A settle stores what is in the ring and writes it, and reads nothing from the log: the entries
 * that skipped the ring are left, also by a drain after it, and the stop says how many.
 */
static int settle_leaves_the_gap(void)
{
	for (size_t mi = 0; mi < COLD_MODE_COUNT; mi++) {
		rr_topic_def_t d = make_def(2, 64u * MB);
		rr_apply_t *w;
		uint64_t left = 99;

		CHECK(setup() == 0);
		CHECK(new_apply(&app, app_buf, &cold_modes[mi], &d, &w) == 0);
		CHECK(cold_range(NULL, w, 2, 10, 5, 300) == 0);
		CHECK(!rr_apply_store_behind(w));
		CHECK(rr_apply_store_settle(w, &left) == RR_OK && left == 4);
		CHECK(rr_apply_store_index(w) == 5 && rr_apply_written_index(w) == 5);
		CHECK(visible(w) == 21 && atomic_load(&cold_reads) == 0 && rr_apply_store_behind(w));
		CHECK(rr_apply_store_drain(w) == RR_OK);
		CHECK(rr_apply_store_index(w) == 5 && atomic_load(&cold_reads) == 0);
		lines_begin();
		rr_apply_store_stop(w);
		lines_end();
		CHECK(atomic_load(&left_lines) == 1 && atomic_load(&cold_reads) == 0);
		CHECK(rr_apply_store_behind(w));
		rr_apply_destroy(w);
		clean();
	}

	return 0;
}

static int test_settle_leaves_the_gap(void)
{
	int failed = settle_leaves_the_gap();

	lines_end();
	return failed;
}

/*
 * No checkpoint is begun past the store: not after a settle that left entries, and not after a
 * stop that did. A store that has every entry, running or stopped, takes one.
 */
static int test_checkpoint_refused_behind(void)
{
	for (size_t mi = 0; mi < COLD_MODE_COUNT; mi++) {
		rr_topic_def_t d = make_def(2, 64u * MB);
		rr_apply_t *w;
		rr_meta_t m;
		uint64_t index = 0;
		uint64_t left = 0;

		/* Running and caught up, then settled with entries left, then stopped with them. */
		CHECK(setup() == 0);
		CHECK(new_apply(&app, app_buf, &cold_modes[mi], &d, &w) == 0);
		CHECK(cold_range(NULL, w, 2, 4, 5, 300) == 0 && rr_apply_store_drain(w) == RR_OK);
		CHECK(!rr_apply_store_behind(w));
		CHECK(rr_apply_checkpoint_begin(w, &index) == RR_OK && index == 3);
		rr_apply_checkpoint_abandon(w);
		CHECK(cold_range(NULL, w, 4, 12, 5, 300) == 0);
		CHECK(rr_apply_store_settle(w, &left) == RR_OK && left == 4);
		CHECK(rr_apply_store_behind(w));
		CHECK(rr_apply_checkpoint_begin(w, &index) == RR_ERR_INVALID);
		rr_apply_store_stop(w);
		CHECK(rr_apply_store_behind(w));
		CHECK(rr_apply_checkpoint_begin(w, &index) == RR_ERR_INVALID);
		rr_meta_init(&m, GROUP);
		CHECK(rr_apply_checkpoint(w, &m) == RR_ERR_INVALID);
		rr_meta_free(&m);
		rr_apply_destroy(w);
		clean();

		/* Stopped with nothing left. */
		CHECK(setup() == 0);
		CHECK(new_apply(&app, app_buf, &cold_modes[mi], &d, &w) == 0);
		CHECK(cold_range(NULL, w, 2, 12, 5, 300) == 0 && rr_apply_store_drain(w) == RR_OK);
		rr_apply_store_stop(w);
		CHECK(!rr_apply_store_behind(w));
		rr_meta_init(&m, GROUP);
		CHECK(rr_apply_checkpoint(w, &m) == RR_OK && m.applied_index == 11);
		rr_meta_free(&m);
		rr_apply_destroy(w);
		clean();
	}

	return 0;
}

/*
 * The caught-up line that a behind line owes comes once the store has every entry and no skip
 * began for a second, from a poll or from a drain; a stop prints it without the wait, and not at
 * all when it leaves entries.
 */
static int cold_log_caught_up(void)
{
	rr_topic_def_t d = make_def(2, 64u * MB);
	rr_apply_t *w;

	/* Polls only (0), then drains only (1), after the one skip. */
	for (int drains = 0; drains < 2; drains++) {
		CHECK(setup() == 0);
		atomic_store(&clock_us, 5000000u);
		CHECK(new_apply(&app, app_buf, &clock_mode, &d, &w) == 0);
		lines_begin();
		CHECK(cold_episode(w, 2) == 0 && atomic_load(&behind_lines) == 1);
		CHECK((drains ? rr_apply_store_drain(w) : rr_apply_store_poll(w)) == RR_OK);
		CHECK((drains ? rr_apply_store_drain(w) : rr_apply_store_poll(w)) == RR_OK);
		CHECK(rr_apply_store_index(w) == 2 && atomic_load(&caught_up_lines) == 0);
		atomic_fetch_add(&clock_us, 1000000u);
		CHECK((drains ? rr_apply_store_drain(w) : rr_apply_store_poll(w)) == RR_OK);
		CHECK(atomic_load(&caught_up_lines) == 1);
		CHECK((drains ? rr_apply_store_drain(w) : rr_apply_store_poll(w)) == RR_OK);
		CHECK(atomic_load(&caught_up_lines) == 1);
		CHECK(cold_episode(w, 3) == 0 && atomic_load(&behind_lines) == 2);
		lines_end();
		rr_apply_destroy(w);
		clean();
	}

	/* A group that falls behind again within the second owes the line until it stays ahead. */
	CHECK(setup() == 0);
	atomic_store(&clock_us, 5000000u);
	CHECK(new_apply(&app, app_buf, &clock_mode, &d, &w) == 0);
	lines_begin();
	CHECK(cold_episode(w, 2) == 0 && rr_apply_store_drain(w) == RR_OK);
	atomic_fetch_add(&clock_us, 600000u);
	CHECK(cold_episode(w, 3) == 0 && rr_apply_store_drain(w) == RR_OK);
	CHECK(atomic_load(&behind_lines) == 1);
	atomic_fetch_add(&clock_us, 600000u);
	CHECK(rr_apply_store_poll(w) == RR_OK && atomic_load(&caught_up_lines) == 0);
	atomic_fetch_add(&clock_us, 400000u);
	CHECK(rr_apply_store_poll(w) == RR_OK && atomic_load(&caught_up_lines) == 1);
	lines_end();
	rr_apply_destroy(w);
	clean();

	/* A stop does not wait for the second. */
	CHECK(setup() == 0);
	atomic_store(&clock_us, 5000000u);
	CHECK(new_apply(&app, app_buf, &clock_mode, &d, &w) == 0);
	lines_begin();
	CHECK(cold_episode(w, 2) == 0 && rr_apply_store_drain(w) == RR_OK);
	CHECK(atomic_load(&caught_up_lines) == 0);
	rr_apply_store_stop(w);
	CHECK(atomic_load(&caught_up_lines) == 1 && atomic_load(&left_lines) == 0);
	lines_end();
	rr_apply_destroy(w);
	clean();

	/* A stop that leaves the skipped entry says that, and not that the store caught up. */
	CHECK(setup() == 0);
	atomic_store(&clock_us, 5000000u);
	CHECK(new_apply(&app, app_buf, &clock_mode, &d, &w) == 0);
	lines_begin();
	CHECK(cold_episode(w, 2) == 0 && atomic_load(&behind_lines) == 1);
	rr_apply_store_stop(w);
	CHECK(atomic_load(&caught_up_lines) == 0 && atomic_load(&left_lines) == 1);
	lines_end();
	rr_apply_destroy(w);
	clean();
	return 0;
}

static int test_cold_log_caught_up(void)
{
	int failed = cold_log_caught_up();

	lines_end();
	return failed;
}

#ifdef RR_TEST_HOOKS
/*
 * A store thread whose writers are stalled: both cold buffers fill and the store reads no
 * further, a poll and a drain are still answered, the drain with the stall status. Once the
 * writers write, the rest is read and the files are the reference's.
 */
static int cold_buffers_wait_stalled(void)
{
	static const mode_t m = {.writers = 2, .manual = false, .ring = 4, .cold = true};
	rr_topic_def_t d = make_def(2, 64u * MB);
	rr_apply_t *r;
	rr_apply_t *w;
	uint32_t rolls = 0;
	rr_status_t st = RR_ERR_IO;

	CHECK(setup() == 0);
	CHECK(new_apply(&ref, ref_buf, NULL, &d, &r) == 0);
	CHECK(new_apply(&app, app_buf, &m, &d, &w) == 0);
	atomic_store(&fail_st, (int) RR_ERR_NOSPACE);
	atomic_store(&fail_runs, 1000000u);

	/* The caller keeps none of them: each one is read from the log, however fast the store is. */
	for (uint64_t n = 2; n < 192; n++) {
		rr_txlog_entry_t e;
		bool in_ring = true;

		CHECK(cold_commit(n, 1, 64u * KB, &e) == 0);
		CHECK(cold_apply(r, w, &e, false, &in_ring) == 0 && !in_ring);
	}

	for (int i = 0; i < 5000 && atomic_load(&cold_reads) < 100u; i++) {
		rr_clock_sleep_ms(1);
	}

	rr_clock_sleep_ms(50);

	uint32_t read = atomic_load(&cold_reads);

	CHECK(read >= 100 && read < 190 && rr_apply_store_index(w) == 1u + read);
	CHECK(rr_apply_store_poll(w) == RR_OK);

	uint64_t start = now_us();

	CHECK(rr_apply_store_drain(w) == RR_ERR_NOSPACE && now_us() - start < 3000000u);
	CHECK(atomic_load(&cold_reads) == read && rr_apply_written_index(w) == 1);
	atomic_store(&fail_runs, 0u);

	/* The writers try again each second. */
	for (int i = 0; i < 100 && st != RR_OK; i++) {
		rr_clock_sleep_ms(100);
		st = rr_apply_store_drain(w);
		CHECK(st == RR_OK || st == RR_ERR_NOSPACE);
	}

	CHECK(st == RR_OK && atomic_load(&cold_reads) == 190);
	CHECK(rr_apply_store_index(w) == 191 && rr_apply_written_index(w) == 191);
	CHECK(visible(w) == visible(r));
	rr_apply_destroy(r);
	rr_apply_destroy(w);
	CHECK(same_files(2, &rolls) == 0);
	clean();
	return 0;
}

static int test_cold_buffers_wait_stalled(void)
{
	int failed = cold_buffers_wait_stalled();

	atomic_store(&fail_runs, 0u);
	return failed;
}

/*
 * A stalled writer keeps a run of an entry read from the log at its head past the store's stop:
 * the cold buffer it reads stays until the apply is destroyed, and the run is written from it.
 */
static int cold_buffers_outlive_the_store_stop(void)
{
	static const mode_t m = {.writers = 1, .manual = false, .ring = 4, .cold = true};
	rr_topic_def_t d = make_def(1, 64u * MB);
	rr_apply_t *r;
	rr_apply_t *w;
	rr_txlog_entry_t e[3];
	uint32_t rolls = 0;
	bool in_ring = true;
	rr_mem_stats_t base;
	rr_mem_stats_t now;

	CHECK(setup() == 0);
	CHECK(new_apply(&ref, ref_buf, NULL, &d, &r) == 0);
	CHECK(new_apply(&app, app_buf, &m, &d, &w) == 0);

	for (uint64_t n = 2; n < 5; n++) {
		CHECK(cold_commit(n, 20, KB, &e[n - 2u]) == 0);
		CHECK(rr_apply_entry(r, &e[n - 2u]) == RR_OK);
	}

	atomic_store(&fail_st, (int) RR_ERR_NOSPACE);
	atomic_store(&fail_runs, 1000000u);
	rr_mem_get_stats(RR_MEM_TXN, &base);

	for (uint64_t n = 2; n < 5; n++) {
		CHECK(cold_apply(NULL, w, &e[n - 2u], false, &in_ring) == 0 && !in_ring);
	}

	for (int i = 0; i < 5000 && rr_apply_store_index(w) < 4u; i++) {
		rr_clock_sleep_ms(1);
	}

	CHECK(rr_apply_store_index(w) == 4 && rr_apply_store_drain(w) == RR_ERR_NOSPACE);
	rr_apply_store_stop(w);
	rr_mem_get_stats(RR_MEM_TXN, &now);

	/* Half of the buffer's first size: what else is allocated here is a few hundred bytes. */
	CHECK(now.used_bytes >= base.used_bytes + 2u * MB);
	atomic_store(&fail_runs, 0u);

	for (int i = 0; i < 5000 && rr_apply_written_index(w) < 4u; i++) {
		rr_clock_sleep_ms(1);
	}

	CHECK(rr_apply_written_index(w) == 4);
	rr_apply_destroy(w);
	rr_mem_get_stats(RR_MEM_TXN, &now);
	CHECK(now.used_bytes < base.used_bytes + 2u * MB);
	rr_apply_destroy(r);
	CHECK(same_bytes(1, &rolls) == 0);
	clean();
	return 0;
}

static int test_cold_buffers_outlive_the_store_stop(void)
{
	int failed = cold_buffers_outlive_the_store_stop();

	atomic_store(&fail_runs, 0u);
	return failed;
}
#endif

int main(void)
{
	rr_header_t h = {
	    .name = "trace", .name_len = 5, .value = (const uint8_t *) "abc123", .value_len = 6};
	uint64_t files = 0;

	/* A full notes ring holds one sealed file open per note: 1,024, above a usual soft limit. */
	CHECK(rr_fd_limit_raise(&files) == RR_OK && files >= 2048u);

	values = rr_alloc(RR_MEM_TXN, RR_MESSAGE_HARD_MAX_BYTES + 256u);
	scratch = rr_alloc(RR_MEM_TXN, RR_TXN_ENTRY_MAX_BYTES);
	CHECK(values != NULL && scratch != NULL);
	CHECK(rr_hdrblock_encode(&h, 1, hdr, sizeof(hdr), &hdr_len) == RR_OK);

	for (size_t i = 0; i < RR_MESSAGE_HARD_MAX_BYTES + 256u; i++) {
		values[i] = (uint8_t) (i * 131u + 17u);
	}

	int failed = 0;

	on_caller = true;
	rr_meta_init(&saved_image, GROUP);
	failed |= test_many_entries();
	failed |= test_duplicates();
	failed |= test_drop();
	failed |= test_checkpoint();
	failed |= test_checkpoint_saved_on_the_store();
	failed |= test_checkpoint_save_waits_for_the_sync();
	failed |= test_checkpoint_save_fails();
	failed |= test_checkpoint_abandoned_while_saving();
	failed |= test_checkpoint_stop_pending();
	failed |= test_decisions();
	failed |= test_notes_full_and_stop();
	failed |= test_bursts();
	failed |= test_written_follows_the_runs();
	failed |= test_skip_and_catch_up();
	failed |= test_cold_hysteresis();
	failed |= test_cold_kinds();
	failed |= test_cold_checkpoint();
	failed |= test_cold_buffers_wait_for_written();
	failed |= test_cold_large_entry();
	failed |= test_cold_read_fails();
	failed |= test_cold_nomem();
	failed |= test_push_waits_without_cold_read();
	failed |= test_cold_threads();
	failed |= test_cold_role();
	failed |= test_cold_log_limited();
	failed |= test_settle_leaves_the_gap();
	failed |= test_checkpoint_refused_behind();
	failed |= test_cold_log_caught_up();
#ifdef RR_TEST_HOOKS
	failed |= test_checkpoint_before_the_next_entry();
	failed |= test_checkpoint_drain_order();
	failed |= test_checkpoint_ready_is_written();
	failed |= test_store_failure();
	failed |= test_stall_drain_and_stop();
	failed |= test_stop_takes_notes();
	failed |= test_cold_buffers_wait_stalled();
	failed |= test_cold_buffers_outlive_the_store_stop();
#endif

	rr_meta_free(&saved_image);
	rr_free(values);
	rr_free(scratch);
	clean();

	if (failed == 0) {
		printf("apply_store: all passed (wakes = %llu)\n",
		       (unsigned long long) atomic_load(&wakes));
	}

	return failed;
}
