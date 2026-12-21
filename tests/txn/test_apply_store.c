/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/abi/ext.h"
#include "ratchet/abi/hooks.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/limits.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/drop_payload.h"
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

#ifdef RR_TEST_HOOKS
static _Atomic uint32_t fail_runs;
static _Atomic int fail_st;
/* split: the store's first writer thread to write stalls, the other waits while hold is set. */
static _Atomic bool split;
static _Atomic uint32_t split_claimed;
static _Atomic bool hold;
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

	s->job_count = 0;
	s->drops = 0;
	s->drop_files = 0;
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
} mode_t;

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
	                            .ctx = s};
	rr_apply_log_ops_t log = {read_prepare, NULL};

	CHECK(rr_apply_create(0, buf, a) == RR_OK);
	rr_apply_set_topic_ops(*a, &ops);
	rr_apply_set_log_ops(*a, &log);
	rr_apply_set_ext_role(*a, GROUP, 0);

	if (m != NULL) {
		rr_apply_writers_config_t wc = {
		    .count = m->writers, .manual = m->manual, .wake = on_wake, .ctx = s};
		rr_apply_store_config_t sc = {
		    .manual = m->manual, .ring_entries = m->ring, .wake = on_wake, .ctx = s};

		if (with_save) {
			sc.save = test_save;
			sc.save_ctx = s;
		}

#ifdef RR_TEST_HOOKS
		wc.test_fail = test_fail;
		sc.test_step = test_step;
#endif
		CHECK(rr_apply_writers_start(*a, &wc) == RR_OK);
		CHECK(rr_apply_store_start(*a, &sc) == RR_OK);
		CHECK(rr_apply_store_start(*a, &sc) == RR_ERR_INVALID);
	}

	size_t len = 0;

	CHECK(rr_topic_create_encode(d, "", topic_pay, &len) == RR_OK);

	rr_txlog_entry_t e = entry_of(1, RR_TXLOG_TOPIC_CREATE, topic_pay, len);

	CHECK(rr_apply_entry(*a, &e) == RR_OK);
	CHECK(rr_apply_store_drain(*a) == RR_OK);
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

/* The same files at the same bases byte for byte, and the same seal jobs. */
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

static uint64_t visible(const rr_apply_t *a)
{
	return atomic_load(rr_apply_topic_visible(a, TOPIC));
}

static const mode_t modes[] = {
    {0, true, 8}, {2, true, 8}, {0, false, 8}, {2, false, 8}, {3, false, 0}};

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
	static const mode_t wrap0 = {0, false, 8};
	static const mode_t wrap2 = {2, false, 8};
	static const mode_t wide0 = {0, false, 0};
	static const mode_t wide3 = {3, false, 0};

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

typedef int (*hook_count_fn)(int which);

/* Counter which of the test extension: 19 counts after_apply, 23 is the last kind (-1: failed). */
static int hook_count(const rr_dl_t *dl, int which)
{
	rr_dl_fn_t fn = NULL;

	return rr_dl_sym(dl, "rr_test_ext_hook_count", &fn) == RR_OK ? ((hook_count_fn) fn)(which)
	                                                             : -1000;
}

/*
 * A stop behind a stalled writer fires each pending after_apply once: the written entries with
 * result 0 before the stop, the entries the writer never wrote with result 1 at the stop.
 */
static int test_stop_fires_pending_events(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t spec = {.path = EXT_GOOD};
	rr_dl_t dl;
	int failed = 0;

	CHECK(rr_dl_open(EXT_GOOD, &dl) == RR_OK);

	if (rr_ext_load(&spec, 1, NULL, &m) != RR_OK) {
		rr_dl_close(&dl);
		CHECK(false);
	}

	for (size_t mi = 1; mi < MODE_COUNT; mi += 2) {
		rr_topic_def_t d = make_def(2, 64u * MB);
		rr_apply_t *w;
		rr_txlog_entry_t e;

		if (setup() != 0 || new_apply(&app, app_buf, &modes[mi], &d, &w) != 0) {
			failed = 1;
			break;
		}

		int base = hook_count(&dl, 19);

		if (make_commit(w, 2, 20, KB, &e) != 0 || rr_apply_entry(w, &e) != RR_OK ||
		    rr_apply_store_drain(w) != RR_OK || hook_count(&dl, 19) != base + 1 ||
		    hook_count(&dl, 23) != RR_EXT_ENTRY_COMMIT) {
			fprintf(stderr, "FAIL %s:%d mode %zu: written entry\n", __FILE__, __LINE__, mi);
			rr_apply_destroy(w);
			clean();
			failed = 1;
			continue;
		}

		atomic_store(&fail_st, (int) RR_ERR_NOSPACE);
		atomic_store(&fail_runs, 1000000u);

		bool ok = true;

		for (uint64_t n = 3; n < 6 && ok; n++) {
			ok = make_commit(w, n, 20, KB, &e) == 0 && rr_apply_entry(w, &e) == RR_OK;
		}

		ok = ok && rr_apply_store_drain(w) == RR_ERR_NOSPACE && rr_apply_written_index(w) == 2 &&
		     hook_count(&dl, 19) == base + 1;
		rr_apply_store_stop(w);
		ok = ok && hook_count(&dl, 19) == base + 4 && hook_count(&dl, 23) == -1;
		atomic_store(&fail_runs, 0u);
		rr_apply_destroy(w);
		clean();

		if (!ok) {
			fprintf(stderr, "FAIL %s:%d mode %zu: count %d, last %d\n", __FILE__, __LINE__, mi,
			        hook_count(&dl, 19) - base, hook_count(&dl, 23));
			failed = 1;
		}
	}

	atomic_store(&fail_runs, 0u);
	rr_ext_unload(m);
	rr_dl_close(&dl);
	return failed;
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
 * Each decided entry's after_apply fires once, with result 1.
 */
static int stall_drain_and_stop(const rr_dl_t *dl)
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

		int base = hook_count(dl, 19);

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
		CHECK(hook_count(dl, 19) == base + 10 && hook_count(dl, 23) == -1);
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
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t spec = {.path = EXT_GOOD};
	rr_dl_t dl;

	CHECK(rr_dl_open(EXT_GOOD, &dl) == RR_OK);

	if (rr_ext_load(&spec, 1, NULL, &m) != RR_OK) {
		rr_dl_close(&dl);
		CHECK(false);
	}

	int failed = stall_drain_and_stop(&dl);

	atomic_store(&fail_runs, 0u);
	rr_log_set_sink(NULL, NULL);
	rr_ext_unload(m);
	rr_dl_close(&dl);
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
#ifdef RR_TEST_HOOKS
	failed |= test_checkpoint_before_the_next_entry();
	failed |= test_checkpoint_drain_order();
	failed |= test_store_failure();
	failed |= test_stop_fires_pending_events();
	failed |= test_stall_drain_and_stop();
	failed |= test_stop_takes_notes();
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
