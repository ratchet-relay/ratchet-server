/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/crypto/crypto.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/format/txn_payload.h"
#include "ratchet/platform/dir.h"
#include "ratchet/storage/segment_files.h"
#include "ratchet/storage/txlog.h"
#include "ratchet/txn/apply.h"
#include "rr_bench.h"

typedef struct apply_run {
	bench_manifest_t m;
	uint8_t kek[RR_KEY_BYTES];
	rr_txlog_t *log;
	rr_segment_t *segs[RR_TOPIC_PARTITIONS_MAX];
	uint8_t *segment_buf;
	rr_apply_t *apply;
	char topic_dir[RR_PATH_MAX];
} apply_run_t;

static rr_status_t open_log(apply_run_t *run, const char *fixture)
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

	return st;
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

static rr_status_t measure_entry(apply_run_t *run, const rr_txlog_entry_t *e, bench_report_t *r)
{
	bench_sample_t before;
	bench_sample_t after;
	rr_status_t st = bench_sample_take(&before);

	if (st == RR_OK) {
		st = rr_apply_entry(run->apply, e);
	}

	if (st == RR_OK) {
		st = bench_sample_take(&after);
	}

	if (st == RR_OK) {
		bench_report_add(r, &before, &after);
	}

	return st;
}

static rr_status_t measure_sync(apply_run_t *run, bench_report_t *r)
{
	bench_sample_t before;
	bench_sample_t after;
	uint64_t synced = 0;
	rr_status_t st = bench_sample_take(&before);

	if (st == RR_OK) {
		st = rr_apply_sync(run->apply, &synced);
	}

	if (st == RR_OK) {
		st = bench_sample_take(&after);
	}

	if (st == RR_OK) {
		bench_report_add(r, &before, &after);
	}

	return st;
}

/* Apply entries from start on until count messages are in, or the log ends. */
static rr_status_t apply_all(apply_run_t *run, uint64_t start, uint64_t count, rr_txlog_buf_t *buf,
                             bench_report_t *r)
{
	uint64_t last = rr_txlog_last_index(run->log);
	rr_status_t st = RR_OK;

	for (uint64_t i = start; st == RR_OK && i <= last && r->messages < count; i++) {
		rr_txlog_entry_t e;

		st = rr_txlog_read(run->log, i, buf, &e);

		if (st == RR_OK && e.kind != RR_TXLOG_COMMIT && e.kind != RR_TXLOG_NOOP) {
			fprintf(stderr, "rr_bench: the fixture log has an entry of kind %u at index %llu\n",
			        (unsigned) e.kind, (unsigned long long) i);
			st = RR_ERR_CORRUPT;
		}

		if (st == RR_OK) {
			st = measure_entry(run, &e, r);
		}

		rr_txn_reader_t reader;

		if (st == RR_OK && e.kind == RR_TXLOG_COMMIT) {
			st = rr_txn_reader_open(e.payload, e.payload_len, &reader);
		}

		if (st == RR_OK && e.kind == RR_TXLOG_COMMIT) {
			r->messages += reader.msg_count;
			r->transactions++;
		}
	}

	return st == RR_OK ? measure_sync(run, r) : st;
}

rr_status_t bench_apply_run(const bench_apply_t *a, bench_report_t *r)
{
	apply_run_t *run = RR_NEW(RR_MEM_MISC, apply_run_t);
	rr_txlog_buf_t buf = {0};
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
		st = open_log(run, a->fixture);
	}

	if (st == RR_OK) {
		st = bench_join(topics, sizeof(topics), a->dir, "topics");
	}

	if (st == RR_OK) {
		st = open_segments(run, topics);
	}

	if (st == RR_OK) {
		st = first_commit(run, &buf, &start);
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

		rr_apply_topic_t t = {.topic_id = run->m.topic_id,
		                      .partition_count = run->m.f.partitions,
		                      .segments = run->segs,
		                      .next_seq = 1,
		                      .def = &def};

		st = rr_apply_add_topic(run->apply, &t);
	}

	if (st == RR_OK) {
		st = apply_all(run, start, a->count == 0 ? UINT64_MAX : a->count, &buf, r);
	}

	rr_apply_destroy(run->apply);

	for (uint32_t p = 0; p < RR_TOPIC_PARTITIONS_MAX; p++) {
		rr_segment_close(run->segs[p]);
	}

	rr_txlog_buf_free(&buf);
	rr_txlog_close(run->log);
	rr_free(run->segment_buf);
	rr_crypto_cleanse(run->kek, sizeof(run->kek));
	rr_free(run);
	return st;
}
