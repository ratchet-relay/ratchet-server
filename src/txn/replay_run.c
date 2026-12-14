/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/txn/replay.h"

void rr_replay_result_free(rr_replay_result_t *r)
{
	rr_apply_destroy(r->apply);
	rr_meta_free(&r->meta);
	memset(r, 0, sizeof(*r));
}

static const rr_replay_topic_t *find_topic(const rr_replay_config_t *cfg, uint32_t topic_id)
{
	for (size_t i = 0; i < cfg->topic_count; i++) {
		if (cfg->topics[i].topic_id == topic_id) {
			return &cfg->topics[i];
		}
	}

	return NULL;
}

/* A segment with fewer messages than the checkpoint means lost data. */
static rr_status_t check_topic(const rr_replay_topic_t *t, const rr_meta_topic_t *mt)
{
	if (mt == NULL) {
		return RR_OK;
	}

	if (mt->partition_count != t->partition_count) {
		RR_LOG_ERROR("topic %u has %u partitions, the checkpoint says %u", t->topic_id,
		             t->partition_count, mt->partition_count);
		return RR_ERR_CORRUPT;
	}

	for (uint32_t p = 0; p < t->partition_count; p++) {
		if (t->segments == NULL || t->segments[p] == NULL) {
			return RR_ERR_INVALID;
		}

		if (rr_segment_next_offset(t->segments[p]) < mt->next_offsets[p]) {
			RR_LOG_ERROR("segment of topic %u partition %u is behind the checkpoint", t->topic_id,
			             p);
			return RR_ERR_CORRUPT;
		}
	}

	return RR_OK;
}

/* A topic that the checkpoint holds with its config: open its segments through the ops. */
static rr_status_t add_saved_topic(const rr_replay_config_t *cfg, const rr_meta_topic_t *mt,
                                   rr_apply_t *a)
{
	rr_topic_def_t def;

	bool files = cfg->topic_ops != NULL && !cfg->topic_ops->definitions_only;

	if (cfg->topic_ops == NULL || !rr_meta_topic_def(mt, &def)) {
		RR_LOG_ERROR("topic %u is in the checkpoint but not in the topic list", mt->topic_id);
		return RR_ERR_CORRUPT;
	}

	rr_segment_t **segs = rr_zalloc(RR_MEM_TXN, mt->partition_count, sizeof(*segs));

	if (segs == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_status_t st =
	    files ? cfg->topic_ops->open_topic(cfg->topic_ops->ctx, &def, mt->next_offsets, segs)
		      : RR_OK;

	if (st == RR_OK && files) {
		rr_replay_topic_t rt = {
		    .topic_id = mt->topic_id, .partition_count = mt->partition_count, .segments = segs};

		st = check_topic(&rt, mt);
	}

	if (st == RR_OK) {
		rr_apply_topic_t at = {.topic_id = mt->topic_id,
		                       .partition_count = mt->partition_count,
		                       .segments = segs,
		                       .next_seq = mt->next_seq,
		                       .next_offsets = mt->next_offsets,
		                       .def = &def,
		                       .first_seq = mt->first_seq};

		st = rr_apply_add_topic(a, &at);
	}

	rr_free(segs);
	return st;
}

static rr_status_t add_topics(const rr_replay_config_t *cfg, const rr_meta_t *meta, rr_apply_t *a)
{
	for (size_t i = 0; i < meta->topic_count; i++) {
		if (find_topic(cfg, meta->topics[i].topic_id) == NULL) {
			rr_status_t st = add_saved_topic(cfg, &meta->topics[i], a);

			if (st != RR_OK) {
				return st;
			}
		}
	}

	for (size_t i = 0; i < cfg->topic_count; i++) {
		const rr_replay_topic_t *t = &cfg->topics[i];
		const rr_meta_topic_t *mt = rr_meta_find_topic(meta, t->topic_id);
		rr_status_t st = check_topic(t, mt);

		if (st != RR_OK) {
			return st;
		}

		rr_apply_topic_t at = {.topic_id = t->topic_id,
		                       .partition_count = t->partition_count,
		                       .segments = t->segments,
		                       .next_seq = mt != NULL ? mt->next_seq : 1,
		                       .next_offsets = mt != NULL ? mt->next_offsets : NULL,
		                       .def = NULL,
		                       .first_seq = mt != NULL ? mt->first_seq : 0};

		st = rr_apply_add_topic(a, &at);

		if (st != RR_OK) {
			return st;
		}
	}

	return RR_OK;
}

/* The log must reach the applied index and still hold every entry after it. */
static rr_status_t check_log(const rr_txlog_t *log, uint64_t applied)
{
	uint64_t last = rr_txlog_last_index(log);

	if (applied > last) {
		RR_LOG_ERROR("the log ends at %llu, below the applied index %llu",
		             (unsigned long long) last, (unsigned long long) applied);
		return RR_ERR_CORRUPT;
	}

	if (applied < last && rr_txlog_first_index(log) > applied + 1) {
		RR_LOG_ERROR("the log starts at %llu, after the applied index %llu",
		             (unsigned long long) rr_txlog_first_index(log), (unsigned long long) applied);
		return RR_ERR_CORRUPT;
	}

	return RR_OK;
}

static rr_status_t apply_log(rr_txlog_t *log, rr_apply_t *a, uint64_t *count)
{
	rr_txlog_buf_t buf = {0};
	rr_status_t st = RR_OK;
	uint64_t last = rr_txlog_last_index(log);

	for (uint64_t i = rr_apply_applied_index(a) + 1; i <= last && st == RR_OK; i++) {
		rr_txlog_entry_t e;

		st = rr_txlog_read(log, i, &buf, &e);

		if (st == RR_OK) {
			st = rr_apply_entry(a, &e);
			(*count)++;
		}
	}

	rr_txlog_buf_free(&buf);
	return st;
}

/* Seed the prepared and decided tables from the checkpoint. */
static rr_status_t seed_prepared(rr_apply_t *a, const rr_meta_t *meta)
{
	rr_prepared_row_t *rows = NULL;
	rr_status_t st = RR_OK;

	if (meta->prepared_count > 0) {
		rows = rr_alloc(RR_MEM_TXN, meta->prepared_count * sizeof(*rows));

		if (rows == NULL) {
			return RR_ERR_NOMEM;
		}
	}

	for (size_t i = 0; i < meta->prepared_count; i++) {
		const rr_meta_prepared_t *p = &meta->prepared[i];

		rows[i] = (rr_prepared_row_t) {.index = p->index,
		                               .producer_id = p->producer_id,
		                               .txn_seq = p->txn_seq,
		                               .prepare_ts_us = p->prepare_ts_us,
		                               .payload_len = p->payload_len,
		                               .msg_count = p->msg_count};

		memcpy(rows[i].owner, p->owner, RR_PRINCIPAL_HASH_BYTES);
	}

	st = rr_apply_prepared_load(a, rows, meta->prepared_count);
	rr_free(rows);

	for (size_t i = 0; i < meta->decided_count && st == RR_OK; i++) {
		st = rr_apply_decided_add(a, meta->decided[i].index, meta->decided[i].decided_ts_us,
		                          (rr_txn_outcome_t) meta->decided[i].outcome,
		                          meta->decided[i].owner);
	}

	return st;
}

/* The apply reads a PREPARE entry from the log that replay owns. */
typedef struct replay_reader {
	rr_txlog_t *log;
	rr_txlog_buf_t buf;
} replay_reader_t;

static rr_status_t replay_read_prepare(void *ctx, uint64_t index, uint8_t *out, size_t len)
{
	replay_reader_t *r = ctx;
	rr_txlog_entry_t e;
	rr_status_t st = rr_txlog_read(r->log, index, &r->buf, &e);

	if (st != RR_OK) {
		return st;
	}

	if (e.kind != RR_TXLOG_PREPARE || e.payload_len != len) {
		return RR_ERR_CORRUPT;
	}

	memcpy(out, e.payload, len);
	return RR_OK;
}

static rr_status_t seed_cursors(rr_apply_t *a, const rr_meta_t *m)
{
	rr_cursor_t *rows = NULL;

	if (m->cursor_count > 0) {
		rows = rr_alloc(RR_MEM_TXN, m->cursor_count * sizeof(*rows));

		if (rows == NULL) {
			return RR_ERR_NOMEM;
		}
	}

	for (size_t i = 0; i < m->cursor_count; i++) {
		memset(&rows[i], 0, sizeof(rows[i]));
		rows[i].topic_id = m->cursors[i].topic_id;
		rows[i].generation = m->cursors[i].generation;
		rows[i].value = m->cursors[i].value;
		memcpy(rows[i].name, m->cursors[i].name, sizeof(rows[i].name));
	}

	rr_status_t st = rr_apply_cursor_load(a, rows, m->cursor_count);

	rr_free(rows);
	return st;
}

static rr_status_t seed_leases(rr_apply_t *a, const rr_meta_t *m)
{
	rr_lease_t *rows = NULL;

	if (m->lease_count > 0) {
		rows = rr_alloc(RR_MEM_TXN, m->lease_count * sizeof(*rows));

		if (rows == NULL) {
			return RR_ERR_NOMEM;
		}
	}

	for (size_t i = 0; i < m->lease_count; i++) {
		memset(&rows[i], 0, sizeof(rows[i]));
		rows[i].topic_id = m->leases[i].topic_id;
		rows[i].owner_node = m->leases[i].owner_node;
		rows[i].owner_session = m->leases[i].owner_session;
		memcpy(rows[i].name, m->leases[i].name, sizeof(rows[i].name));
	}

	rr_status_t st = rr_apply_lease_load(a, rows, m->lease_count);

	rr_free(rows);
	return st;
}

rr_status_t rr_replay_open(const rr_replay_config_t *cfg, rr_replay_result_t *out)
{
	memset(out, 0, sizeof(*out));

	rr_status_t st = rr_meta_load(cfg->meta_dir, cfg->group_id, &out->meta);

	if (st != RR_OK && st != RR_ERR_NOT_FOUND) {
		goto cleanup;
	}

	st = check_log(cfg->log, out->meta.applied_index);

	if (st == RR_OK) {
		st = rr_apply_create(out->meta.applied_index, cfg->segment_buf, &out->apply);
	}

	if (st == RR_OK) {
		rr_apply_set_ext_role(out->apply, cfg->group_id, 0);
	}

	if (st == RR_OK && cfg->topic_ops != NULL) {
		rr_apply_set_topic_ops(out->apply, cfg->topic_ops);
	}

	if (st == RR_OK) {
		st = rr_apply_acl_load(out->apply, out->meta.acl_version, out->meta.acl_rules,
		                       out->meta.acl_count);
	}

	if (st == RR_OK) {
		st = rr_apply_group_load(out->apply, &out->meta);
	}

	if (st == RR_OK && cfg->default_group_row) {
		st = rr_apply_group_seed_default(out->apply);
	}

	if (st == RR_OK) {
		st = seed_cursors(out->apply, &out->meta);
	}

	if (st == RR_OK) {
		st = seed_leases(out->apply, &out->meta);
	}

	if (st == RR_OK) {
		st = seed_prepared(out->apply, &out->meta);
	}

	if (st == RR_OK) {
		rr_apply_set_topic_id_hwm(out->apply, out->meta.topic_id_hwm);
		st = add_topics(cfg, &out->meta, out->apply);
	}

	if (st != RR_OK) {
		goto cleanup;
	}

	rr_apply_set_last_commit_ts(out->apply, out->meta.last_commit_time);

	uint64_t log_term = rr_txlog_last_term(cfg->log);

	out->term = out->meta.term > log_term ? out->meta.term : log_term;
	out->last_commit_ts_us = out->meta.last_commit_time;
	return RR_OK;

cleanup:
	rr_replay_result_free(out);
	return st;
}

rr_status_t rr_replay_run(const rr_replay_config_t *cfg, rr_replay_result_t *out)
{
	rr_status_t st = rr_replay_open(cfg, out);

	if (st != RR_OK) {
		return st;
	}

	replay_reader_t reader = {.log = cfg->log};
	rr_apply_log_ops_t ops = {.read_prepare = replay_read_prepare, .ctx = &reader};

	rr_apply_set_log_ops(out->apply, &ops);
	st = rr_apply_ids_restore(out->apply);

	if (st == RR_OK) {
		st = apply_log(cfg->log, out->apply, &out->entries_applied);
	}

	rr_txlog_buf_free(&reader.buf);
	memset(&ops, 0, sizeof(ops));
	rr_apply_set_log_ops(out->apply, &ops);

	if (st == RR_OK) {
		st = rr_apply_checkpoint(out->apply, &out->meta);
	}

	if (st == RR_OK) {
		st = rr_meta_save(cfg->meta_dir, &out->meta);
	}

	if (st != RR_OK) {
		goto cleanup;
	}

	out->last_commit_ts_us = rr_apply_last_commit_ts(out->apply);
	RR_LOG_INFO("replay done: %llu entries applied, applied index %llu",
	            (unsigned long long) out->entries_applied,
	            (unsigned long long) rr_apply_applied_index(out->apply));
	return RR_OK;

cleanup:
	rr_replay_result_free(out);
	return st;
}
