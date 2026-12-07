/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <string.h>

#include "ratchet/core/mem.h"
#include "txn_apply_internal.h"

void rr_apply_set_last_commit_ts(rr_apply_t *a, uint64_t ts_us)
{
	a->last_commit_ts_us = ts_us;
}

uint64_t rr_apply_last_commit_ts(const rr_apply_t *a)
{
	return a->last_commit_ts_us;
}

static rr_status_t record_topic(const apply_topic_t *t, rr_meta_t *m)
{
	uint64_t *offsets = rr_alloc(RR_MEM_TXN, 2u * (size_t) t->part_count * sizeof(*offsets));

	if (offsets == NULL) {
		return RR_ERR_NOMEM;
	}

	uint64_t *bytes = offsets + t->part_count;

	for (uint32_t p = 0; p < t->part_count; p++) {
		offsets[p] = t->parts[p].next_offset;
		bytes[p] = t->parts[p].seg != NULL ? rr_segment_size_bytes(t->parts[p].seg) : 0;
	}

	rr_status_t st = rr_meta_set_topic(m, t->id, t->next_seq, t->part_count, offsets);

	if (st == RR_OK) {
		st = rr_meta_set_topic_active_bytes(m, t->id, bytes, t->part_count);
	}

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

rr_status_t rr_apply_checkpoint(rr_apply_t *a, rr_meta_t *m)
{
	uint64_t synced = 0;
	rr_status_t st = rr_apply_sync(a, &synced);

	if (st != RR_OK) {
		return st;
	}

	m->applied_index = synced;
	m->last_commit_time = a->last_commit_ts_us;

	if (a->topic_id_hwm > m->topic_id_hwm) {
		m->topic_id_hwm = a->topic_id_hwm;
	}

	st = rr_meta_set_acl(m, rr_acl_table_version(a->acl), rr_acl_table_rules(a->acl),
	                     rr_acl_table_count(a->acl));

	if (st != RR_OK) {
		return st;
	}

	st = rr_meta_set_groups(m, a->group_id_hwm, a->groups, a->group_count);

	if (st != RR_OK) {
		return st;
	}

	m->applied_members = a->members;
	m->founded_index = a->founded_index;
	m->members_changed_index = a->members_changed_index;

	st = record_prepared(a, m);

	if (st != RR_OK) {
		return st;
	}

	st = record_cursors(a, m);

	if (st != RR_OK) {
		return st;
	}

	st = record_leases(a, m);

	if (st != RR_OK) {
		return st;
	}

	/* A dropped topic must not come back at a restart. */
	for (size_t i = m->topic_count; i > 0; i--) {
		if (rr_apply_find_topic(a, m->topics[i - 1].topic_id) == SIZE_MAX) {
			st = rr_meta_remove_topic(m, m->topics[i - 1].topic_id);

			if (st != RR_OK) {
				return st;
			}
		}
	}

	for (size_t i = 0; i < a->topic_count; i++) {
		st = record_topic(&a->topics[i], m);

		if (st != RR_OK) {
			return st;
		}
	}

	return RR_OK;
}
