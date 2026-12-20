/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdlib.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/alter_payload.h"
#include "ratchet/format/drop_payload.h"
#include "ratchet/format/ext_payload.h"
#include "ratchet/format/partition.h"
#include "txn_writer_internal.h"

size_t rr_apply_store_find(const apply_store_t *s, uint32_t topic_id)
{
	size_t lo = 0;
	size_t hi = s->topic_count;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;

		if (s->topics[mid].id == topic_id) {
			return mid;
		}

		if (s->topics[mid].id < topic_id) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}

	return SIZE_MAX;
}

rr_status_t rr_apply_store_add_topic(apply_store_t *s, const rr_apply_topic_t *t,
                                     rr_topic_marks_t *marks, bool files)
{
	apply_store_part_t *parts = rr_zalloc(RR_MEM_TXN, t->partition_count, sizeof(*parts));
	apply_store_topic_t *topics =
	    parts != NULL ? rr_realloc(RR_MEM_TXN, s->topics, (s->topic_count + 1) * sizeof(*topics))
		              : NULL;

	if (topics == NULL) {
		rr_free(parts);
		return RR_ERR_NOMEM;
	}

	for (uint32_t p = 0; p < t->partition_count; p++) {
		parts[p].seg = t->segments[p];
		parts[p].next_offset = t->next_offsets != NULL ? t->next_offsets[p] : 0;

		if (files && t->def != NULL) {
			parts[p].file_bytes = rr_segment_size_bytes(t->segments[p]);
			parts[p].file_next = rr_segment_next_offset(t->segments[p]);
		}
	}

	size_t at = s->topic_count;

	while (at > 0 && topics[at - 1].id > t->topic_id) {
		topics[at] = topics[at - 1];
		at--;
	}

	topics[at] = (apply_store_topic_t) {.id = t->topic_id,
	                                    .part_count = t->partition_count,
	                                    .next_seq = t->next_seq,
	                                    .marks = marks,
	                                    .parts = parts,
	                                    .has_def = t->def != NULL};

	if (t->def != NULL) {
		topics[at].def = *t->def;
	}

	rr_topic_marks_retain(marks);
	s->topics = topics;
	s->topic_count++;
	return RR_OK;
}

static void free_topic(const apply_store_topic_t *t)
{
	rr_free(t->parts);
	rr_free(t->vis);
	rr_topic_marks_release(t->marks);
}

rr_status_t rr_apply_store_remove_topic(apply_store_t *s, uint32_t topic_id, uint64_t index)
{
	size_t ti = rr_apply_store_find(s, topic_id);

	if (ti == SIZE_MAX) {
		return RR_ERR_CORRUPT;
	}

	const apply_store_topic_t *t = &s->topics[ti];
	rr_status_t st = rr_apply_writer_drop(s, t, index);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot take a dropped topic from its writers, status %d, apply stopped "
		             "(topic_id = %u)",
		             (int) st, (unsigned) topic_id);
		return st;
	}

	free_topic(t);

	for (size_t i = ti + 1; i < s->topic_count; i++) {
		s->topics[i - 1] = s->topics[i];
	}

	s->topic_count--;
	return RR_OK;
}

void rr_apply_store_set_def(apply_store_t *s, const rr_topic_def_t *def)
{
	size_t ti = rr_apply_store_find(s, def->topic_id);

	if (ti != SIZE_MAX && s->topics[ti].has_def) {
		s->topics[ti].def = *def;
	}
}

void rr_apply_store_free(apply_store_t *s)
{
	for (size_t i = 0; i < s->topic_count; i++) {
		free_topic(&s->topics[i]);
	}

	rr_free(s->topics);
	rr_free(s->slots);
	rr_free(s->views);

	/* What a store thread made stays until here: a stalled writer may still wake it. */
	if (s->notes != NULL) {
		rr_free(s->ring);
		rr_free(s->notes);
		rr_free(s->dir_head);
		rr_cond_destroy(&s->raft_cv);
		rr_cond_destroy(&s->cv);
		rr_mutex_destroy(&s->mu);
		s->ring = NULL;
		s->notes = NULL;
		s->dir_head = NULL;
	}

	rr_free(s->own_segment_buf);
	s->own_segment_buf = NULL;
	s->topics = NULL;
	s->slots = NULL;
	s->views = NULL;
	s->topic_count = 0;
	s->scratch_cap = 0;
}

rr_status_t rr_apply_store_scratch_reserve(apply_store_t *s, size_t count)
{
	if (count <= s->scratch_cap) {
		return RR_OK;
	}

	size_t cap = s->scratch_cap * 2 > count ? s->scratch_cap * 2 : count;
	apply_slot_t *slots = rr_realloc(RR_MEM_TXN, s->slots, cap * sizeof(*slots));

	if (slots == NULL) {
		return RR_ERR_NOMEM;
	}

	s->slots = slots;

	rr_message_view_t *views = rr_realloc(RR_MEM_TXN, s->views, cap * sizeof(*views));

	if (views == NULL) {
		return RR_ERR_NOMEM;
	}

	s->views = views;
	s->scratch_cap = cap;
	return RR_OK;
}

static int slot_cmp(const void *pa, const void *pb)
{
	const apply_slot_t *a = pa;
	const apply_slot_t *b = pb;

	if (a->topic_idx != b->topic_idx) {
		return a->topic_idx < b->topic_idx ? -1 : 1;
	}

	if (a->part != b->part) {
		return a->part < b->part ? -1 : 1;
	}

	if (a->seq != b->seq) {
		return a->seq < b->seq ? -1 : 1;
	}

	return 0;
}

/* The runs of the topic of s->slots[first], whose slots are sorted by topic then partition. */
static uint32_t count_runs(const apply_store_t *s, size_t first, size_t kept)
{
	uint32_t runs = 1;

	for (size_t i = first + 1; i < kept && s->slots[i].topic_idx == s->slots[first].topic_idx;
	     i++) {
		if (s->slots[i].part != s->slots[i - 1].part) {
			runs++;
		}
	}

	return runs;
}

/*
 * Give every message that v does not drop its sequence and partition, in log order, in s->slots.
 * RR_ERR_CORRUPT for a topic that is not in the table: the decide half took the entry.
 */
static rr_status_t fill_slots(apply_store_t *s, rr_txn_reader_t r, const apply_verdict_t *v,
                              size_t *kept)
{
	bool drops = (v->flags & APPLY_VERDICT_HAS_DROPS) != 0;
	apply_store_topic_t *t = NULL;

	*kept = 0;

	if (drops && v->msg_count != r.msg_count) {
		return RR_ERR_CORRUPT;
	}

	for (uint32_t i = 0; i < r.msg_count; i++) {
		rr_txn_msg_t m;
		size_t pos = r.pos;

		if (rr_txn_reader_next(&r, &m) != RR_OK) {
			return RR_ERR_CORRUPT;
		}

		if (drops && rr_apply_verdict_dropped(v, i)) {
			continue;
		}

		if (t == NULL || t->id != m.topic_id) {
			size_t ti = rr_apply_store_find(s, m.topic_id);

			if (ti == SIZE_MAX) {
				return RR_ERR_CORRUPT;
			}

			t = &s->topics[ti];
		}

		apply_slot_t *slot = &s->slots[*kept];

		slot->topic_idx = (uint32_t) (t - s->topics);
		slot->part = rr_partition_for(m.rec.idem_key, t->part_count);
		slot->seq = t->next_seq++;
		slot->pos = (uint32_t) pos;
		slot->rec_bytes = (uint32_t) (r.pos - pos - RR_TXN_MSG_PREFIX_BYTES);
		(*kept)++;
	}

	return RR_OK;
}

void rr_apply_prepared_buf_release(apply_prepared_buf_t *b)
{
	if (b != NULL && --b->refs == 0) {
		rr_free(b);
	}
}

/*
 * Hand the messages of a payload that r has just opened to the writers, a run per partition.
 * shared: the payload is that buffer, see rr_apply_writer_push.
 */
static rr_status_t store_messages(apply_store_t *s, const uint8_t *payload, size_t len,
                                  const rr_txn_reader_t *r, uint64_t commit_ts_us,
                                  const apply_verdict_t *v, apply_prepared_buf_t *shared)
{
	size_t kept = 0;

	if (r->msg_count == 0) {
		return RR_OK;
	}

	rr_status_t st = rr_apply_store_scratch_reserve(s, r->msg_count);

	if (st == RR_OK) {
		st = fill_slots(s, *r, v, &kept);
	}

	if (st != RR_OK || kept == 0) {
		return st;
	}

	s->entry_messages = (uint32_t) kept;
	qsort(s->slots, kept, sizeof(s->slots[0]), slot_cmp);

	size_t first = 0;
	uint64_t ticket = 0;

	while (first < kept) {
		size_t end = first + 1;
		uint32_t ti = s->slots[first].topic_idx;
		apply_store_topic_t *t = &s->topics[ti];

		while (end < kept && s->slots[end].topic_idx == ti &&
		       s->slots[end].part == s->slots[first].part) {
			end++;
		}

		if (first == 0 || s->slots[first - 1].topic_idx != ti) {
			st = rr_apply_visible_open(t, t->next_seq, count_runs(s, first, kept), &ticket);

			if (st != RR_OK) {
				return st;
			}
		}

		apply_run_t run;

		rr_apply_run_make(s, payload, len, commit_ts_us, first, end, ticket, &run);
		st = s->failed ? RR_ERR_IO : rr_apply_writer_push(s, &run, &s->slots[first], shared);

		if (st != RR_OK) {
			return st;
		}

		first = end;
	}

	return RR_OK;
}

static rr_status_t store_commit(apply_store_t *s, const rr_txlog_entry_t *e,
                                const apply_verdict_t *v)
{
	rr_txn_reader_t r;

	if (rr_txn_reader_open(e->payload, e->payload_len, &r) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	if (!r.decision) {
		return store_messages(s, e->payload, e->payload_len, &r, r.commit_ts_us, v, NULL);
	}

	if (s->log_ops.read_prepare == NULL) {
		return RR_ERR_UNIMPL;
	}

	apply_prepared_buf_t *buf = rr_alloc(RR_MEM_TXN, sizeof(*buf) + v->prepare_len);

	if (buf == NULL) {
		return RR_ERR_NOMEM;
	}

	buf->refs = 1;

	rr_txn_reader_t p;
	rr_status_t st =
	    s->log_ops.read_prepare(s->log_ops.ctx, r.prepare_index, buf->data, v->prepare_len);

	if (st == RR_OK && (rr_txn_reader_open(buf->data, v->prepare_len, &p) != RR_OK || p.decision ||
	                    p.owner == NULL)) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		st = store_messages(s, buf->data, v->prepare_len, &p, r.commit_ts_us, v, buf);
		s->entry_messages = 0;
	}

	rr_apply_prepared_buf_release(buf);
	return st;
}

/* A TOPIC_CREATE, or a TOPIC_ATTACH of a topic or of its settings. */
static rr_status_t store_create(apply_store_t *s, const rr_txlog_entry_t *e,
                                const apply_verdict_t *v)
{
	rr_topic_def_t def;
	char new_group[RR_TOPIC_NAME_MAX];
	bool attach = e->kind == RR_TXLOG_TOPIC_ATTACH;
	rr_status_t st = attach ? rr_topic_attach_decode(e->payload, e->payload_len, &def)
	                        : rr_topic_create_decode(e->payload, e->payload_len, &def, new_group);

	if (st != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	size_t ti = rr_apply_store_find(s, def.topic_id);

	if ((v->flags & APPLY_VERDICT_SETTINGS_ONLY) != 0) {
		if (ti == SIZE_MAX || !s->topics[ti].has_def) {
			return RR_ERR_CORRUPT;
		}

		rr_topic_def_t next = s->topics[ti].def;

		next.retention_ms = def.retention_ms;
		next.max_message_bytes = def.max_message_bytes;
		next.segment_bytes = def.segment_bytes;
		next.settings_version = def.settings_version;
		rr_apply_store_set_def(s, &next);
		return RR_OK;
	}

	if (ti != SIZE_MAX || v->segments == NULL || v->marks == NULL) {
		return RR_ERR_CORRUPT;
	}

	if (!attach) {
		def.settings_version = 1;
		def.ext_version = 1;
	}

	rr_apply_topic_t t = {.topic_id = def.topic_id,
	                      .partition_count = def.partition_count,
	                      .segments = v->segments,
	                      .next_seq = 1,
	                      .next_offsets = NULL,
	                      .def = &def};

	st = rr_apply_store_add_topic(s, &t, v->marks, !s->topic_ops.definitions_only);

	if (st != RR_OK) {
		return st;
	}

	return rr_apply_writer_table_add(s, &s->topics[rr_apply_store_find(s, def.topic_id)]);
}

static rr_status_t store_drop(apply_store_t *s, const rr_txlog_entry_t *e)
{
	rr_drop_t d;

	if (rr_drop_decode(e->payload, e->payload_len, &d) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	return rr_apply_store_remove_topic(s, d.topic_id, e->index);
}

static rr_status_t store_detach(apply_store_t *s, const rr_txlog_entry_t *e)
{
	rr_detach_t d;

	if (rr_detach_decode(e->payload, e->payload_len, &d) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	size_t ti = rr_apply_store_find(s, d.topic_id);

	if (ti == SIZE_MAX) {
		return RR_ERR_CORRUPT;
	}

	if (!s->topics[ti].has_def || s->topic_ops.detach == NULL) {
		if (s->running) {
			apply_note_t n = {.kind = (uint8_t) APPLY_NOTE_DETACH};

			rr_apply_store_note(s, &n);
		}

		return RR_OK;
	}

	/* The files go once the writers wrote past the entry: a writer behind makes the floor file. */
	return rr_apply_writer_detach(s, &d, e->index);
}

static rr_status_t store_alter(apply_store_t *s, const rr_txlog_entry_t *e)
{
	rr_alter_t alter;

	if (rr_alter_decode(e->payload, e->payload_len, &alter) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	size_t ti = rr_apply_store_find(s, alter.topic_id);

	if (ti == SIZE_MAX || !s->topics[ti].has_def) {
		return RR_ERR_CORRUPT;
	}

	rr_topic_def_t next = s->topics[ti].def;

	if ((alter.mask & RR_ALTER_RETENTION) != 0) {
		next.retention_ms = alter.retention_ms;
	}

	if ((alter.mask & RR_ALTER_MAX_MESSAGE) != 0) {
		next.max_message_bytes = alter.max_message_bytes;
	}

	if ((alter.mask & RR_ALTER_SEGMENT) != 0) {
		next.segment_bytes = alter.segment_bytes;
	}

	next.settings_version++;
	rr_apply_store_set_def(s, &next);
	return RR_OK;
}

static rr_status_t store_ext(apply_store_t *s, const rr_txlog_entry_t *e)
{
	rr_ext_change_t c;

	if (rr_ext_change_decode(e->payload, e->payload_len, &c) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	size_t ti = rr_apply_store_find(s, c.topic_id);

	if (ti == SIZE_MAX || !s->topics[ti].has_def) {
		return RR_ERR_CORRUPT;
	}

	const rr_topic_def_t *def = &s->topics[ti].def;
	rr_topic_def_t next = *def;

	next.ext_count = (uint32_t) c.count;
	next.ext_version = c.expected_version + 1u;
	memset(next.exts, 0, sizeof(next.exts));

	for (size_t i = 0; i < c.count; i++) {
		next.exts[i] = c.rows[i].ext;
		next.exts[i].flags = (uint8_t) (c.rows[i].ext.flags & RR_TOPIC_EXT_APPLY_HOOKS);
		next.exts[i].blob_version = next.ext_version;

		if ((c.rows[i].ext.flags & RR_TOPIC_EXT_KEEP_BLOB) == 0) {
			continue;
		}

		next.exts[i].blob_version = 0;

		for (size_t j = 0; j < def->ext_count; j++) {
			if (strcmp(def->exts[j].name, c.rows[i].ext.name) == 0) {
				next.exts[i].blob_version = def->exts[j].blob_version;
				break;
			}
		}
	}

	rr_apply_store_set_def(s, &next);
	return rr_apply_writer_table_def(s, &s->topics[ti]);
}

static rr_status_t store_kind(apply_store_t *s, const rr_txlog_entry_t *e, const apply_verdict_t *v)
{
	if ((v->flags & APPLY_VERDICT_IGNORED) != 0) {
		return RR_OK;
	}

	switch (e->kind) {
		case RR_TXLOG_COMMIT:
			return store_commit(s, e, v);
		case RR_TXLOG_TOPIC_CREATE:
		case RR_TXLOG_TOPIC_ATTACH:
			return store_create(s, e, v);
		case RR_TXLOG_TOPIC_DROP:
		case RR_TXLOG_TOPIC_DETACH:
			return store_drop(s, e);
		case RR_TXLOG_DETACH:
			return store_detach(s, e);
		case RR_TXLOG_TOPIC_ALTER:
			return store_alter(s, e);
		case RR_TXLOG_TOPIC_EXT:
			return store_ext(s, e);
		default:
			return RR_OK;
	}
}

rr_status_t rr_apply_store_entry(apply_store_t *s, const rr_txlog_entry_t *e,
                                 const apply_verdict_t *v)
{
	if (s->failed) {
		return RR_ERR_IO;
	}

	if (e->index != s->applied_index + 1u || v->index != e->index) {
		return RR_ERR_INVALID;
	}

	s->entry_messages = 0;

	rr_status_t st = store_kind(s, e, v);

	if (st != RR_OK) {
		s->failed = !s->gave_up;
		return st;
	}

	s->applied_index = e->index;
	return RR_OK;
}
