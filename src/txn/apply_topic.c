/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdint.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "txn_apply_internal.h"

void rr_apply_set_topic_ops(rr_apply_t *a, const rr_apply_topic_ops_t *ops)
{
	a->topic_ops = *ops;
	a->store.topic_ops = *ops;
}

void rr_apply_set_ext_role(rr_apply_t *a, uint32_t group_id, uint32_t role)
{
	a->ext_group_id = group_id;
	a->ext_role = (uint8_t) role;

	/* A running store takes the role from each entry. */
	if (!a->store.running) {
		a->store.group_id = group_id;
		a->store.role = (uint8_t) role;
	}
}

rr_status_t rr_apply_find_topic_name(const rr_apply_t *a, const char *name, uint32_t *id)
{
	for (size_t i = 0; i < a->topic_count; i++) {
		if (a->topics[i].has_def && strcmp(a->topics[i].def.name, name) == 0) {
			*id = a->topics[i].id;
			return RR_OK;
		}
	}

	return RR_ERR_NOT_FOUND;
}

uint32_t rr_apply_next_topic_id(const rr_apply_t *a)
{
	return a->topic_id_hwm == UINT32_MAX ? 0 : a->topic_id_hwm + 1u;
}

uint32_t rr_apply_topic_id_hwm(const rr_apply_t *a)
{
	return a->topic_id_hwm;
}

void rr_apply_set_topic_id_hwm(rr_apply_t *a, uint32_t hwm)
{
	if (hwm > a->topic_id_hwm) {
		a->topic_id_hwm = hwm;
	}
}

uint64_t rr_apply_topics_epoch(const rr_apply_t *a)
{
	return a->topics_epoch;
}

/* Add a topic whose id and name are free. v takes its handles and a reference of its marks. */
static rr_status_t add_new(rr_apply_t *a, const rr_topic_def_t *def, apply_verdict_t *v)
{
	bool files = !a->topic_ops.definitions_only;

	if (files && a->topic_ops.open_topic == NULL) {
		return RR_ERR_UNIMPL;
	}

	rr_segment_t **segs = rr_zalloc(RR_MEM_TXN, def->partition_count, sizeof(*segs));

	if (segs == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_status_t st = files ? a->topic_ops.open_topic(a->topic_ops.ctx, def, NULL, segs) : RR_OK;
	rr_topic_marks_t *marks = NULL;

	if (st == RR_OK) {
		rr_apply_topic_t t = {.topic_id = def->topic_id,
		                      .partition_count = def->partition_count,
		                      .segments = segs,
		                      .next_seq = 1,
		                      .next_offsets = NULL,
		                      .def = def};

		st = rr_apply_topic_add_row(a, &t, &marks);
	}

	if (st == RR_OK && files) {
		uint8_t failed = 0;

		for (uint32_t i = 0; i < def->ext_count; i++) {
			if (rr_apply_ext_notify(a, def, 0, def->exts[i].name, false, true, false, NULL, 0) !=
			    0) {
				failed |= (uint8_t) (1u << i);
			}
		}

		rr_apply_ext_failed_store(a, def->topic_id, failed);
	}

	if (st != RR_OK) {
		rr_free(segs);
		return st;
	}

	a->topics_epoch++;
	rr_topic_marks_retain(marks);
	v->segments = segs;
	v->marks = marks;
	return RR_OK;
}

static bool id_or_name_used(const rr_apply_t *a, const rr_topic_def_t *def)
{
	uint32_t other = 0;

	return def->topic_id <= a->topic_id_hwm ||
	       rr_apply_find_topic_name(a, def->name, &other) == RR_OK;
}

rr_status_t rr_apply_topic_create(rr_apply_t *a, const rr_txlog_entry_t *e, apply_verdict_t *v)
{
	rr_topic_def_t def;
	char new_group[RR_TOPIC_NAME_MAX];

	if (rr_topic_create_decode(e->payload, e->payload_len, &def, new_group) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	def.settings_version = 1;
	def.ext_version = 1;

	if (id_or_name_used(a, &def)) {
		RR_LOG_WARN("topic create at log index %llu ignored: id used before or name in use "
		            "(topic_id = %u)",
		            (unsigned long long) e->index, (unsigned) def.topic_id);
		a->entry_refused = RR_ERR_EXISTS;
		v->flags |= APPLY_VERDICT_IGNORED;
		return RR_OK;
	}

	if (!rr_apply_group_fits(a, def.group_id, new_group)) {
		RR_LOG_WARN("topic create at log index %llu ignored: its group does not exist, or the new "
		            "group is in use (topic_id = %u, group = %u)",
		            (unsigned long long) e->index, (unsigned) def.topic_id,
		            (unsigned) def.group_id);
		a->entry_refused = new_group[0] != '\0' ? RR_ERR_CONFLICT : RR_ERR_NOT_FOUND;
		v->flags |= APPLY_VERDICT_IGNORED;
		return RR_OK;
	}

	rr_status_t st = RR_OK;

	if (new_group[0] != '\0') {
		rr_meta_group_t row = {.id = def.group_id, .changed_index = e->index};

		row.place.flags = RR_GROUP_FLAG_ALL_NODES;
		memcpy(row.name, new_group, sizeof(row.name));
		st = rr_apply_group_add(a, &row);
	}

	return st == RR_OK ? add_new(a, &def, v) : st;
}

rr_status_t rr_apply_attach_entry(rr_apply_t *a, const rr_txlog_entry_t *e, apply_verdict_t *v)
{
	rr_topic_def_t def;

	if (rr_topic_attach_decode(e->payload, e->payload_len, &def) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	size_t ti = rr_apply_find_topic(a, def.topic_id);

	if (ti == SIZE_MAX && !id_or_name_used(a, &def)) {
		return add_new(a, &def, v);
	}

	rr_topic_def_t *old = ti == SIZE_MAX ? NULL : &a->topics[ti].def;

	/* An attach from a leader that was behind: the topic is gone, or has these settings already. */
	if (old == NULL || !a->topics[ti].has_def || strcmp(old->name, def.name) != 0 ||
	    old->settings_version >= def.settings_version) {
		RR_LOG_INFO("topic attach at log index %llu changes nothing (topic_id = %u)",
		            (unsigned long long) e->index, (unsigned) def.topic_id);
		v->flags |= APPLY_VERDICT_IGNORED;
		return RR_OK;
	}

	rr_topic_def_t next = *old;

	next.retention_ms = def.retention_ms;
	next.max_message_bytes = def.max_message_bytes;
	next.segment_bytes = def.segment_bytes;
	next.settings_version = def.settings_version;
	v->flags |= APPLY_VERDICT_SETTINGS_ONLY;
	return rr_apply_settings(a, old, &next, e->index);
}
