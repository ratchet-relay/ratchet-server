/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <string.h>

#include "ratchet/core/assert.h"
#include "ratchet/core/mem.h"
#include "ratchet/storage/segment.h"
#include "txn_apply_internal.h"
#include "txn_writer_internal.h"

void rr_apply_set_last_commit_ts(rr_apply_t *a, uint64_t ts_us)
{
	a->last_commit_ts_us = ts_us;
}

uint64_t rr_apply_last_commit_ts(const rr_apply_t *a)
{
	return a->last_commit_ts_us;
}

/* The decide half of a topic; the store half fills its next offsets at the same index. */
static rr_status_t record_topic(const apply_topic_t *t, rr_meta_t *m)
{
	uint64_t *offsets = rr_zalloc(RR_MEM_TXN, t->part_count, sizeof(*offsets));

	if (offsets == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_status_t st = rr_meta_set_topic(m, t->id, t->next_seq, t->part_count, offsets);

	rr_free(offsets);

	if (st == RR_OK && t->has_def) {
		st = rr_meta_set_topic_def(m, &t->def);
	}

	if (st == RR_OK) {
		st = rr_meta_set_topic_first_seq(
		    m, t->id, atomic_load_explicit(&t->marks->first, memory_order_acquire));
	}

	return st;
}

static rr_status_t record_prepared(const rr_apply_t *a, rr_meta_t *m)
{
	rr_meta_prepared_t *rows = NULL;
	rr_meta_decided_t *dec = NULL;
	rr_status_t st = RR_OK;

	if (a->prepared_count > 0) {
		rows = rr_alloc(RR_MEM_TXN, a->prepared_count * sizeof(*rows));
		st = rows == NULL ? RR_ERR_NOMEM : RR_OK;
	}

	for (size_t i = 0; i < a->prepared_count && st == RR_OK; i++) {
		const apply_prepared_t *p = &a->prepared[i];

		memset(&rows[i], 0, sizeof(rows[i]));
		rows[i].index = p->index;
		rows[i].producer_id = p->producer_id;
		rows[i].txn_seq = p->txn_seq;
		rows[i].prepare_ts_us = p->prepare_ts_us;
		rows[i].payload_len = p->payload_len;
		rows[i].msg_count = p->msg_count;
		memcpy(rows[i].owner, p->owner, RR_PRINCIPAL_HASH_BYTES);
	}

	if (st == RR_OK && a->decided_count > 0) {
		dec = rr_alloc(RR_MEM_TXN, a->decided_count * sizeof(*dec));
		st = dec == NULL ? RR_ERR_NOMEM : RR_OK;
	}

	for (size_t i = 0; i < a->decided_count && st == RR_OK; i++) {
		dec[i].index = a->decided[i].index;
		dec[i].decided_ts_us = a->decided[i].decided_ts_us;
		dec[i].outcome = a->decided[i].outcome;
		memcpy(dec[i].owner, a->decided[i].owner, RR_PRINCIPAL_HASH_BYTES);
	}

	if (st == RR_OK) {
		st = rr_meta_set_prepared(m, rows, a->prepared_count);
	}

	if (st == RR_OK) {
		st = rr_meta_set_decided(m, dec, a->decided_count);
	}

	rr_free(rows);
	rr_free(dec);
	return st;
}

static rr_status_t record_cursors(const rr_apply_t *a, rr_meta_t *m)
{
	size_t count = rr_cursor_table_count(a->cursors);
	rr_meta_cursor_t *rows = NULL;

	if (count > 0) {
		rows = rr_alloc(RR_MEM_TXN, count * sizeof(*rows));

		if (rows == NULL) {
			return RR_ERR_NOMEM;
		}
	}

	for (size_t i = 0; i < count; i++) {
		const rr_cursor_t *c = rr_cursor_table_row(a->cursors, i);

		memset(&rows[i], 0, sizeof(rows[i]));
		rows[i].topic_id = c->topic_id;
		rows[i].generation = c->generation;
		rows[i].value = c->value;
		memcpy(rows[i].name, c->name, sizeof(rows[i].name));
	}

	rr_status_t st = rr_meta_set_cursors(m, rows, count);

	rr_free(rows);
	return st;
}

static rr_status_t record_leases(const rr_apply_t *a, rr_meta_t *m)
{
	size_t count = rr_lease_table_count(a->leases);
	rr_meta_lease_t *rows = NULL;

	if (count > 0) {
		rows = rr_alloc(RR_MEM_TXN, count * sizeof(*rows));

		if (rows == NULL) {
			return RR_ERR_NOMEM;
		}
	}

	for (size_t i = 0; i < count; i++) {
		const rr_lease_t *l = rr_lease_table_row(a->leases, i);

		memset(&rows[i], 0, sizeof(rows[i]));
		rows[i].topic_id = l->topic_id;
		rows[i].owner_node = l->owner_node;
		rows[i].owner_session = l->owner_session;
		memcpy(rows[i].name, l->name, sizeof(rows[i].name));
	}

	rr_status_t st = rr_meta_set_leases(m, rows, count);

	rr_free(rows);
	return st;
}

/* The decide state at the applied index into the new m: not the offsets and the file sizes. */
static rr_status_t capture_state(const rr_apply_t *a, rr_meta_t *m)
{
	m->applied_index = a->applied_index;
	m->last_commit_time = a->last_commit_ts_us;
	m->topic_id_hwm = a->topic_id_hwm;
	m->applied_members = a->members;
	m->founded_index = a->founded_index;
	m->members_changed_index = a->members_changed_index;

	rr_status_t st = rr_meta_set_acl(m, rr_acl_table_version(a->acl), rr_acl_table_rules(a->acl),
	                                 rr_acl_table_count(a->acl));

	if (st == RR_OK) {
		st = rr_meta_set_groups(m, a->group_id_hwm, a->groups, a->group_count);
	}

	if (st == RR_OK) {
		st = record_prepared(a, m);
	}

	if (st == RR_OK) {
		st = record_cursors(a, m);
	}

	if (st == RR_OK) {
		st = record_leases(a, m);
	}

	for (size_t i = 0; i < a->topic_count && st == RR_OK; i++) {
		st = record_topic(&a->topics[i], m);
	}

	return st;
}

/* The store half: the next offset of every partition at the stored index. */
static rr_status_t capture_offsets(const apply_store_t *s, rr_meta_t *m)
{
	if (m->topic_count != s->topic_count) {
		return RR_ERR_CORRUPT;
	}

	for (size_t i = 0; i < m->topic_count; i++) {
		rr_meta_topic_t *mt = &m->topics[i];
		const apply_store_topic_t *at = &s->topics[i];

		if (at->id != mt->topic_id || at->part_count != mt->partition_count) {
			return RR_ERR_CORRUPT;
		}

		for (uint32_t p = 0; p < at->part_count; p++) {
			mt->next_offsets[p] = at->parts[p].next_offset;
		}
	}

	return RR_OK;
}

/* Without writers: sync every partition here and note its size. */
static rr_status_t capture_sizes(const apply_store_t *s, apply_ckpt_t *ck)
{
	size_t topics = s->topic_ops.definitions_only ? 0 : s->topic_count;

	for (size_t t = 0; t < topics; t++) {
		const apply_store_topic_t *at = &s->topics[t];
		rr_meta_topic_t *mt = &ck->cap.topics[t];

		RR_ASSERT(mt->topic_id == at->id);

		for (uint32_t p = 0; p < at->part_count; p++) {
			rr_status_t st = rr_segment_sync(at->parts[p].seg);

			if (st != RR_OK) {
				return st;
			}

			mt->active_bytes[p] = rr_segment_size_bytes(at->parts[p].seg);
		}
	}

	return RR_OK;
}

/* Write the captured state c into m. Other fields of m are not touched. */
static rr_status_t fill_meta(const rr_meta_t *c, rr_meta_t *m)
{
	m->applied_index = c->applied_index;
	m->last_commit_time = c->last_commit_time;

	if (c->topic_id_hwm > m->topic_id_hwm) {
		m->topic_id_hwm = c->topic_id_hwm;
	}

	m->applied_members = c->applied_members;
	m->founded_index = c->founded_index;
	m->members_changed_index = c->members_changed_index;

	rr_status_t st = rr_meta_set_acl(m, c->acl_version, c->acl_rules, c->acl_count);

	if (st == RR_OK) {
		st = rr_meta_set_groups(m, c->group_id_hwm, c->groups, c->group_count);
	}

	if (st == RR_OK) {
		st = rr_meta_set_prepared(m, c->prepared, c->prepared_count);
	}

	if (st == RR_OK) {
		st = rr_meta_set_decided(m, c->decided, c->decided_count);
	}

	if (st == RR_OK) {
		st = rr_meta_set_cursors(m, c->cursors, c->cursor_count);
	}

	if (st == RR_OK) {
		st = rr_meta_set_leases(m, c->leases, c->lease_count);
	}

	/* A dropped topic must not come back at a restart. */
	for (size_t i = m->topic_count; i > 0 && st == RR_OK; i--) {
		if (rr_meta_find_topic(c, m->topics[i - 1].topic_id) == NULL) {
			st = rr_meta_remove_topic(m, m->topics[i - 1].topic_id);
		}
	}

	for (size_t i = 0; i < c->topic_count && st == RR_OK; i++) {
		const rr_meta_topic_t *t = &c->topics[i];
		rr_topic_def_t def;

		st = rr_meta_set_topic(m, t->topic_id, t->next_seq, t->partition_count, t->next_offsets);

		if (st == RR_OK) {
			st =
			    rr_meta_set_topic_active_bytes(m, t->topic_id, t->active_bytes, t->partition_count);
		}

		if (st == RR_OK && rr_meta_topic_def(t, &def)) {
			st = rr_meta_set_topic_def(m, &def);
		}

		if (st == RR_OK) {
			st = rr_meta_set_topic_first_seq(m, t->topic_id, t->first_seq);
		}
	}

	return st;
}

void rr_apply_ckpt_free(apply_ckpt_t *ck)
{
	if (ck != NULL) {
		rr_meta_free(&ck->cap);
		rr_free(ck);
	}
}

void rr_apply_store_ckpt_done(apply_store_t *s, apply_ckpt_t *ck)
{
	/* A failed store publishes its status after the reports that set failed: fail it here. */
	if (ck->acks_left == 0 && ck->status == RR_OK && s->failed) {
		ck->status = RR_ERR_IO;
	} else if (ck->acks_left == 0 && ck->status == RR_OK && s->save != NULL) {
		/* One that a newer begin replaced still has acks out: it is not saved. */
		ck->status = s->save(s->save_ctx, &ck->cap);
		ck->saved = ck->status == RR_OK;
	}

	ck->done = true;

	if (s->running) {
		apply_note_t n = {.kind = (uint8_t) APPLY_NOTE_CKPT};

		/* Who takes the note reads a written index that covers the checkpoint. */
		rr_apply_store_written(s);
		n.u.own = ck;
		rr_apply_store_note(s, &n);
	}
}

void rr_apply_store_ckpt(apply_store_t *s, apply_ckpt_t *ck)
{
	/* A begin abandons the one before: a stalled writer may still hold its SYNC. */
	if (s->ckpt != NULL) {
		apply_ckpt_t *old = s->ckpt;

		s->ckpt = NULL;
		rr_apply_store_ckpt_done(s, old);
	}

	ck->generation = ++s->ckpt_count;
	ck->acks_left = 0;
	ck->status = s->failed ? RR_ERR_IO : capture_offsets(s, &ck->cap);

	if (ck->status == RR_OK && s->writer_count == 0) {
		ck->status = capture_sizes(s, ck);
	} else if (ck->status == RR_OK) {
		/* A SYNC of an abandoned checkpoint that a stalled writer holds is ignored. */
		s->ckpt = ck;
		ck->status = rr_apply_writer_post(s, APPLY_WRUN_SYNC, ck->generation);

		if (ck->acks_left > 0) {
			return;
		}

		s->ckpt = NULL;
	}

	rr_apply_store_ckpt_done(s, ck);
}

void rr_apply_checkpoint_abandon(rr_apply_t *a)
{
	apply_ckpt_t *ck = a->ckpt;

	if (ck == NULL) {
		return;
	}

	a->ckpt = NULL;

	/* The store still holds it: its CKPT note frees it. */
	if (a->store.running && !ck->returned) {
		return;
	}

	if (a->store.ckpt == ck) {
		a->store.ckpt = NULL;
	}

	rr_apply_ckpt_free(ck);
}

rr_status_t rr_apply_checkpoint_begin(rr_apply_t *a, uint64_t *index)
{
	rr_apply_checkpoint_abandon(a);

	if (rr_apply_stopped(a)) {
		return RR_ERR_IO;
	}

	/* The offsets would be older than the index: the next start would skip the entries between. */
	if (rr_apply_store_behind(a)) {
		return RR_ERR_INVALID;
	}

	apply_ckpt_t *ck = rr_zalloc(RR_MEM_TXN, 1, sizeof(*ck));

	if (ck == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_meta_init(&ck->cap, a->ext_group_id);
	ck->index = a->applied_index;

	rr_status_t st = capture_state(a, &ck->cap);

	if (st == RR_OK && a->store.save != NULL && a->topic_ops.checkpoint_fill != NULL) {
		st = a->topic_ops.checkpoint_fill(a->topic_ops.ctx, &ck->cap);
	}

	if (st != RR_OK) {
		rr_apply_ckpt_free(ck);
		return st;
	}

	a->ckpt = ck;

	if (!a->store.running) {
		rr_apply_store_ckpt(&a->store, ck);

		if (ck->done && ck->status != RR_OK) {
			st = ck->status;
			rr_apply_checkpoint_abandon(a);
			return st;
		}
	} else {
		apply_directive_t *d = rr_zalloc(RR_MEM_TXN, 1, sizeof(*d));

		if (d == NULL) {
			rr_apply_checkpoint_abandon(a);
			return RR_ERR_NOMEM;
		}

		d->index = ck->index;
		d->kind = (uint8_t) APPLY_DIRECT_CHECKPOINT;
		d->ckpt = ck;
		rr_apply_store_direct(&a->store, d);
		rr_apply_store_kick(&a->store);
	}

	*index = ck->index;
	return RR_OK;
}

rr_status_t rr_apply_checkpoint_poll(rr_apply_t *a, bool *ready)
{
	*ready = false;

	if (a->ckpt == NULL) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_apply_store_poll(a);

	if (st != RR_OK) {
		return st;
	}

	apply_ckpt_t *ck = a->ckpt;

	/* A topic op that the poll ran may have abandoned it. */
	if (ck == NULL) {
		return RR_OK;
	}

	bool in = a->store.running ? ck->returned : ck->done;

	if (in && ck->status != RR_OK) {
		return ck->status;
	}

	*ready = in;
	return RR_OK;
}

rr_status_t rr_apply_checkpoint_finish(rr_apply_t *a, rr_meta_t *m)
{
	const apply_ckpt_t *ck = a->ckpt;
	bool ready = ck != NULL && (a->store.running ? ck->returned : ck->done);
	rr_status_t st = ready ? ck->status : rr_apply_checkpoint_poll(a, &ready);

	if (st == RR_OK && !ready) {
		return RR_ERR_INVALID;
	}

	if (st == RR_OK) {
		RR_ASSERT(a->store.save == NULL || a->ckpt->saved);
		st = fill_meta(&a->ckpt->cap, m);
	}

	rr_apply_checkpoint_abandon(a);
	return st;
}

rr_status_t rr_apply_checkpoint(rr_apply_t *a, rr_meta_t *m)
{
	uint64_t index = 0;
	rr_status_t st = rr_apply_checkpoint_begin(a, &index);

	if (st == RR_OK) {
		st = rr_apply_store_drain(a);
	}

	if (st == RR_OK) {
		return rr_apply_checkpoint_finish(a, m);
	}

	rr_apply_checkpoint_abandon(a);
	return st;
}
