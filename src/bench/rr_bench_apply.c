/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/crypto/crypto.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/format/txn_payload.h"
#include "ratchet/platform/dir.h"
#include "ratchet/storage/segment_files.h"
#include "ratchet/storage/txlog.h"
#include "ratchet/storage/txlog_reader.h"
#include "ratchet/txn/apply.h"
#include "rr_bench.h"

/* Entries a run reads ahead with writers or a store: a buffer stays until they pass its entry. */
#define APPLY_BUFS 64u

typedef struct apply_run {
	bench_manifest_t m;
	uint8_t kek[RR_KEY_BYTES];
	rr_txlog_t *log;
	rr_txlog_reader_t *cold; /* --cold=on: the store thread reads the fixture's log with it */
	rr_segment_t *segs[RR_TOPIC_PARTITIONS_MAX];
	uint8_t *segment_buf;
	rr_apply_t *apply;
	char topic_dir[RR_PATH_MAX];
	rr_txlog_buf_t bufs[APPLY_BUFS];
} apply_run_t;

static rr_status_t open_log(apply_run_t *run, const char *fixture, bool cold)
{
	static rr_config_t cfg;
	char path[RR_PATH_MAX];
	rr_status_t st = bench_fixture_config(fixture, run->m.f.encryption, &cfg);

	if (st == RR_OK && run->m.f.encryption) {
		st = rr_crypto_load_kek(cfg.global.kek_path, run->kek);
	}

	if (st == RR_OK) {
		st = bench_join(path, sizeof(path), cfg.global.txlog_dir, "1");
	}

	if (st == RR_OK) {
		rr_txlog_config_t lc = {.dir = path,
		                        .group_id = RR_GROUP_DEFAULT_ID,
		                        .file_bytes = cfg.global.txlog_file_bytes,
		                        .kek = run->m.f.encryption ? run->kek : NULL};

		st = rr_txlog_open(&lc, &run->log);
	}

	if (st == RR_OK && cold) {
		st = rr_txlog_reader_open(path, RR_GROUP_DEFAULT_ID, run->m.f.encryption ? run->kek : NULL,
		                          &run->cold);
	}

	return st;
}

/* Store thread. */
static rr_status_t cold_read(void *ctx, uint64_t index, uint8_t *buf, size_t cap, size_t *used,
                             rr_txlog_entry_t *out)
{
	const apply_run_t *run = ctx;

	return rr_txlog_reader_read(run->cold, index, buf, cap, used, out);
}

static rr_status_t open_segments(apply_run_t *run, const char *dir)
{
	char *topic = run->topic_dir;
	rr_status_t st = bench_join(topic, sizeof(run->topic_dir), dir, BENCH_FIXTURE_TOPIC);

	for (uint32_t p = 0; st == RR_OK && p < run->m.f.partitions; p++) {
		char pdir[RR_SEGMENT_DIR_BYTES];
		char path[RR_SEGMENT_DIR_BYTES];

		st = rr_segment_part_dir(topic, p, pdir, sizeof(pdir));

		if (st == RR_OK) {
			st = rr_dir_create_all(pdir);
		}

		if (st == RR_OK) {
			st = rr_segment_file_path(topic, p, 0, path, sizeof(path));
		}

		if (st == RR_OK) {
			rr_segment_config_t sc = {.path = path,
			                          .group_id = RR_GROUP_DEFAULT_ID,
			                          .segment_id = p,
			                          .partition_map_version = 1,
			                          .topic_id = run->m.topic_id,
			                          .kek = run->m.f.encryption ? run->kek : NULL};

			st = rr_segment_create(&sc, &run->segs[p]);
		}
	}

	return st;
}

static void topic_def(const bench_manifest_t *m, rr_topic_def_t *d)
{
	memset(d, 0, sizeof(*d));
	d->topic_id = m->topic_id;
	d->group_id = RR_GROUP_DEFAULT_ID;
	d->partition_count = m->f.partitions;
	d->encrypted = m->f.encryption ? 1u : 0u;
	d->max_message_bytes = m->f.message_bytes;
	d->segment_bytes = m->f.segment_bytes;
	snprintf(d->name, sizeof(d->name), "%s", BENCH_FIXTURE_TOPIC);
}

/* As the server rolls, without the index job: the apply closes old. */
static rr_status_t roll_segment(void *ctx, const rr_topic_def_t *def, uint32_t part,
                                rr_segment_t *old, rr_segment_t **fresh)
{
	apply_run_t *run = ctx;
	char pdir[RR_SEGMENT_DIR_BYTES];
	char path[RR_SEGMENT_DIR_BYTES];
	uint64_t base = rr_segment_next_offset(old);
	rr_segment_t *seg = NULL;
	rr_status_t st = rr_segment_part_dir(run->topic_dir, part, pdir, sizeof(pdir));

	if (st == RR_OK) {
		st = rr_segment_file_path(run->topic_dir, part, base, path, sizeof(path));
	}

	if (st == RR_OK) {
		st = rr_segment_sync(old);
	}

	if (st == RR_OK) {
		rr_segment_config_t sc = {.path = path,
		                          .group_id = RR_GROUP_DEFAULT_ID,
		                          .segment_id = part,
		                          .base_offset = base,
		                          .partition_map_version = 1,
		                          .topic_id = def->topic_id,
		                          .kek = def->encrypted ? run->kek : NULL};

		st = rr_segment_create(&sc, &seg);
	}

	if (st == RR_OK) {
		st = rr_dir_sync(pdir);
	}

	if (st != RR_OK) {
		rr_segment_close(seg);
		return st;
	}

	run->segs[part] = seg;
	*fresh = seg;
	return RR_OK;
}

/* The first COMMIT entry. The entries before it set up the topic, which the run adds itself. */
static rr_status_t first_commit(apply_run_t *run, rr_txlog_buf_t *buf, uint64_t *index)
{
	uint64_t last = rr_txlog_last_index(run->log);

	for (uint64_t i = rr_txlog_first_index(run->log); i <= last; i++) {
		rr_txlog_entry_t e;
		rr_status_t st = rr_txlog_read(run->log, i, buf, &e);

		if (st != RR_OK) {
			return st;
		}

		if (e.kind == RR_TXLOG_COMMIT) {
			*index = i;
			return RR_OK;
		}
	}

	return RR_ERR_NOT_FOUND;
}

/*
 * Apply entries from start on until count messages are in, or the log ends, then sync. One span
 * is measured, less the log reads: writer threads write while the log is read.
 */
static rr_status_t apply_all(apply_run_t *run, uint64_t start, uint64_t count, uint32_t bufs,
                             bench_report_t *r)
{
	uint64_t last = rr_txlog_last_index(run->log);
	bench_report_t reads;
	bench_sample_t begin;
	bench_sample_t end;
	uint64_t messages = 0;
	uint64_t synced = 0;

	memset(&reads, 0, sizeof(reads));

	rr_status_t st = bench_sample_take(&begin);

	for (uint64_t i = start; st == RR_OK && i <= last && messages < count; i++) {
		rr_txlog_entry_t e;

		/* The store or the writers may still read the entry that last used this buffer. */
		if (i - start >= bufs && rr_apply_written_index(run->apply) < i - bufs) {
			st = rr_apply_store_drain(run->apply);
		}

		/* Its time, CPU, reads and allocs leave the span: only the bench reads the log. */
		bench_sample_t before;
		bench_sample_t after;

		if (st == RR_OK) {
			st = bench_sample_take(&before);
		}

		if (st == RR_OK) {
			st = rr_txlog_read(run->log, i, &run->bufs[(i - start) % bufs], &e);
		}

		if (st == RR_OK) {
			st = bench_sample_take(&after);
		}

		if (st == RR_OK) {
			bench_report_add(&reads, &before, &after);
		}

		if (st == RR_OK && e.kind != RR_TXLOG_COMMIT && e.kind != RR_TXLOG_NOOP) {
			fprintf(stderr, "rr_bench: the fixture log has an entry of kind %u at index %llu\n",
			        (unsigned) e.kind, (unsigned long long) i);
			st = RR_ERR_CORRUPT;
		}

		/* With a log reader no entry is kept for the store: it reads each one from the log. */
		bool kept = false;

		if (st == RR_OK) {
			st = rr_apply_entry_keep(run->apply, &e, run->cold == NULL, &kept);
		}

		if (st == RR_OK) {
			st = rr_apply_store_poll(run->apply);
		}

		rr_txn_reader_t reader;

		if (st == RR_OK && e.kind == RR_TXLOG_COMMIT) {
			st = rr_txn_reader_open(e.payload, e.payload_len, &reader);
		}

		if (st == RR_OK && e.kind == RR_TXLOG_COMMIT) {
			messages += reader.msg_count;
			r->transactions++;
		}
	}

	if (st == RR_OK) {
		st = rr_apply_store_drain(run->apply);
	}

	if (st == RR_OK) {
		rr_apply_store_stats_t stats;

		rr_apply_store_stats(run->apply, &stats);
		r->cold_entries = stats.cold_entries;
		r->cold_episodes = stats.cold_episodes;
		rr_apply_store_stop(run->apply);
		st = rr_apply_sync(run->apply, &synced);
	}

	if (st == RR_OK) {
		st = bench_sample_take(&end);
	}

	if (st != RR_OK) {
		return st;
	}

	bench_report_add(r, &begin, &end);
	r->messages = messages;
	r->elapsed_us -= reads.elapsed_us;
	r->user_us -= reads.user_us;
	r->sys_us -= reads.sys_us;
	r->allocs -= reads.allocs;
	r->alloc_bytes -= reads.alloc_bytes;
	r->io.read_calls -= reads.io.read_calls;
	r->io.read_bytes -= reads.io.read_bytes;
	return RR_OK;
}

rr_status_t bench_apply_run(const bench_apply_t *a, bench_report_t *r)
{
	apply_run_t *run = RR_NEW(RR_MEM_MISC, apply_run_t);
	uint64_t start = 0;
	char topics[RR_PATH_MAX];

	memset(r, 0, sizeof(*r));

	if (run == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_status_t st = bench_manifest_load(a->fixture, &run->m);

	if (st == RR_OK) {
		st = bench_make_dir(a->dir);
	}

	if (st == RR_OK) {
		st = open_log(run, a->fixture, a->cold);
	}

	if (st == RR_OK) {
		st = bench_join(topics, sizeof(topics), a->dir, "topics");
	}

	if (st == RR_OK) {
		st = open_segments(run, topics);
	}

	if (st == RR_OK) {
		st = first_commit(run, &run->bufs[0], &start);
	}

	if (st == RR_OK) {
		run->segment_buf = rr_alloc(RR_MEM_SEGMENT, RR_SEGMENT_BUF_BYTES);
		st = run->segment_buf == NULL ? RR_ERR_NOMEM : RR_OK;
	}

	if (st == RR_OK) {
		st = rr_apply_create(start - 1u, run->segment_buf, &run->apply);
	}

	if (st == RR_OK) {
		rr_apply_topic_ops_t ops = {.roll = roll_segment, .ctx = run};
		rr_topic_def_t def;

		topic_def(&run->m, &def);
		rr_apply_set_topic_ops(run->apply, &ops);

		/* The store checks the group of an entry it reads from the log. */
		rr_apply_set_ext_role(run->apply, RR_GROUP_DEFAULT_ID, 0);

		rr_apply_topic_t t = {.topic_id = run->m.topic_id,
		                      .partition_count = run->m.f.partitions,
		                      .segments = run->segs,
		                      .next_seq = 1,
		                      .def = &def};

		st = rr_apply_add_topic(run->apply, &t);
	}

	if (st == RR_OK) {
		rr_apply_writers_config_t wc = {.count = a->writers};

		st = rr_apply_writers_start(run->apply, &wc);
	}

	if (st == RR_OK && (a->store || a->cold)) {
		rr_apply_store_config_t sc = {0};

		if (a->cold) {
			sc.cold_read = cold_read;
			sc.cold_ctx = run;
		}

		st = rr_apply_store_start(run->apply, &sc);
	}

	if (st == RR_OK) {
		st = apply_all(run, start, a->count == 0 ? UINT64_MAX : a->count,
		               a->writers == 0 && !a->store && !a->cold ? 1u : APPLY_BUFS, r);
	}

	rr_apply_destroy(run->apply);

	for (uint32_t p = 0; p < RR_TOPIC_PARTITIONS_MAX; p++) {
		rr_segment_close(run->segs[p]);
	}

	for (uint32_t i = 0; i < APPLY_BUFS; i++) {
		rr_txlog_buf_free(&run->bufs[i]);
	}

	rr_txlog_reader_close(run->cold);
	rr_txlog_close(run->log);
	rr_free(run->segment_buf);
	rr_crypto_cleanse(run->kek, sizeof(run->kek));
	rr_free(run);
	return st;
}
