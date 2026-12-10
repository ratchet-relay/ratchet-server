/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/mem.h"
#include "ratchet/format/file_header.h"
#include "ratchet/storage/metafile.h"
#include "storage_metafile_internal.h"

void rr_meta_init(rr_meta_t *m, uint32_t group_id)
{
	memset(m, 0, sizeof(*m));
	m->group_id = group_id;
	m->group_id_hwm = RR_GROUP_DEFAULT_ID;
}

void rr_meta_free(rr_meta_t *m)
{
	for (size_t i = 0; i < m->topic_count; i++) {
		rr_free(m->topics[i].next_offsets);
		rr_free(m->topics[i].active_bytes);
	}

	rr_free(m->topics);
	rr_free(m->acl_rules);
	rr_free(m->prepared);
	rr_free(m->decided);
	rr_free(m->cursors);
	rr_free(m->local_cursors);
	rr_free(m->leases);
	rr_free(m->groups);
	rr_meta_init(m, m->group_id);
}

static int cursor_cmp(const rr_meta_cursor_t *a, const rr_meta_cursor_t *b)
{
	if (a->topic_id != b->topic_id) {
		return a->topic_id < b->topic_id ? -1 : 1;
	}

	return strcmp(a->name, b->name);
}

/* Check and copy rows. *out gets the copy, NULL for no rows. */
static rr_status_t copy_cursors(const rr_meta_cursor_t *rows, size_t count, rr_meta_cursor_t **out)
{
	if (count > RR_META_CURSORS_MAX || (count > 0 && rows == NULL)) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < count; i++) {
		if (rows[i].topic_id == 0 || !rr_topic_name_valid(rows[i].name) ||
		    (i > 0 && cursor_cmp(&rows[i], &rows[i - 1]) <= 0)) {
			return RR_ERR_INVALID;
		}
	}

	rr_meta_cursor_t *copy = NULL;

	if (count > 0) {
		copy = rr_alloc(RR_MEM_TXLOG, count * sizeof(*copy));

		if (copy == NULL) {
			return RR_ERR_NOMEM;
		}

		memcpy(copy, rows, count * sizeof(*copy));
	}

	*out = copy;
	return RR_OK;
}

rr_status_t rr_meta_set_cursors(rr_meta_t *m, const rr_meta_cursor_t *rows, size_t count)
{
	rr_meta_cursor_t *copy = NULL;
	rr_status_t st = copy_cursors(rows, count, &copy);

	if (st != RR_OK) {
		return st;
	}

	rr_free(m->cursors);
	m->cursors = copy;
	m->cursor_count = count;
	return RR_OK;
}

rr_status_t rr_meta_set_local_cursors(rr_meta_t *m, const rr_meta_cursor_t *rows, size_t count)
{
	rr_meta_cursor_t *copy = NULL;
	rr_status_t st = copy_cursors(rows, count, &copy);

	if (st != RR_OK) {
		return st;
	}

	rr_free(m->local_cursors);
	m->local_cursors = copy;
	m->local_cursor_count = count;
	return RR_OK;
}

static int lease_cmp(const rr_meta_lease_t *a, const rr_meta_lease_t *b)
{
	if (a->topic_id != b->topic_id) {
		return a->topic_id < b->topic_id ? -1 : 1;
	}

	return strcmp(a->name, b->name);
}

rr_status_t rr_meta_set_leases(rr_meta_t *m, const rr_meta_lease_t *rows, size_t count)
{
	if (count > RR_META_LEASES_MAX || (count > 0 && rows == NULL)) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < count; i++) {
		if (rows[i].topic_id == 0 || !rr_topic_name_valid(rows[i].name) ||
		    rows[i].owner_node == 0 || rows[i].owner_session == 0 ||
		    (i > 0 && lease_cmp(&rows[i], &rows[i - 1]) <= 0)) {
			return RR_ERR_INVALID;
		}
	}

	rr_meta_lease_t *copy = NULL;

	if (count > 0) {
		copy = rr_alloc(RR_MEM_TXLOG, count * sizeof(*copy));

		if (copy == NULL) {
			return RR_ERR_NOMEM;
		}

		memcpy(copy, rows, count * sizeof(*copy));
	}

	rr_free(m->leases);
	m->leases = copy;
	m->lease_count = count;
	return RR_OK;
}

rr_status_t rr_meta_set_acl(rr_meta_t *m, uint64_t version, const rr_acl_rule_t *rules,
                            size_t count)
{
	if (count > RR_ACL_RULES_MAX || (count > 0 && rules == NULL)) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < count; i++) {
		if (rr_acl_rule_check(&rules[i]) != RR_OK) {
			return RR_ERR_INVALID;
		}
	}

	rr_acl_rule_t *copy = NULL;

	if (count > 0) {
		copy = rr_alloc(RR_MEM_TXLOG, count * sizeof(*copy));

		if (copy == NULL) {
			return RR_ERR_NOMEM;
		}

		memcpy(copy, rules, count * sizeof(*copy));
	}

	rr_free(m->acl_rules);
	m->acl_rules = copy;
	m->acl_count = count;
	m->acl_version = version;
	return RR_OK;
}

rr_status_t rr_meta_set_groups(rr_meta_t *m, uint32_t hwm, const rr_meta_group_t *rows,
                               size_t count)
{
	uint32_t last = RR_GROUP_DEFAULT_ID - 1u;

	if (count > RR_META_GROUPS_MAX || (count > 0 && rows == NULL)) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < count; i++) {
		if (rows[i].id <= last || memchr(rows[i].name, '\0', sizeof(rows[i].name)) == NULL ||
		    !rr_topic_name_valid(rows[i].name) || !rr_group_place_valid(&rows[i].place)) {
			return RR_ERR_INVALID;
		}

		if ((rows[i].id == RR_GROUP_DEFAULT_ID) !=
		    (strcmp(rows[i].name, RR_GROUP_DEFAULT_NAME) == 0)) {
			return RR_ERR_INVALID;
		}

		last = rows[i].id;
	}

	if (last > hwm) {
		return RR_ERR_INVALID;
	}

	rr_meta_group_t *copy = NULL;

	if (count > 0) {
		copy = rr_alloc(RR_MEM_TXLOG, count * sizeof(*copy));

		if (copy == NULL) {
			return RR_ERR_NOMEM;
		}

		memcpy(copy, rows, count * sizeof(*copy));
	}

	rr_free(m->groups);
	m->groups = copy;
	m->group_count = count;
	m->group_id_hwm = hwm;
	return RR_OK;
}

rr_status_t rr_meta_set_prepared(rr_meta_t *m, const rr_meta_prepared_t *rows, size_t count)
{
	if (count > 0 && rows == NULL) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < count; i++) {
		if (rr_meta_owner_unknown(rows[i].owner) || (i > 0 && rows[i].index <= rows[i - 1].index)) {
			return RR_ERR_INVALID;
		}
	}

	rr_meta_prepared_t *copy = NULL;

	if (count > 0) {
		copy = rr_alloc(RR_MEM_TXLOG, count * sizeof(*copy));

		if (copy == NULL) {
			return RR_ERR_NOMEM;
		}

		memcpy(copy, rows, count * sizeof(*copy));
	}

	rr_free(m->prepared);
	m->prepared = copy;
	m->prepared_count = count;
	return RR_OK;
}

rr_status_t rr_meta_set_decided(rr_meta_t *m, const rr_meta_decided_t *rows, size_t count)
{
	if (count > 0 && rows == NULL) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < count; i++) {
		if ((rows[i].outcome != 1 && rows[i].outcome != 2) ||
		    (i > 0 && rows[i].index <= rows[i - 1].index)) {
			return RR_ERR_INVALID;
		}
	}

	rr_meta_decided_t *copy = NULL;

	if (count > 0) {
		copy = rr_alloc(RR_MEM_TXLOG, count * sizeof(*copy));

		if (copy == NULL) {
			return RR_ERR_NOMEM;
		}

		memcpy(copy, rows, count * sizeof(*copy));
	}

	rr_free(m->decided);
	m->decided = copy;
	m->decided_count = count;
	return RR_OK;
}

const rr_meta_topic_t *rr_meta_find_topic(const rr_meta_t *m, uint32_t topic_id)
{
	for (size_t i = 0; i < m->topic_count; i++) {
		if (m->topics[i].topic_id == topic_id) {
			return &m->topics[i];
		}
	}

	return NULL;
}

bool rr_meta_topic_def(const rr_meta_topic_t *t, rr_topic_def_t *out)
{
	if (t->name[0] == '\0') {
		return false;
	}

	memset(out, 0, sizeof(*out));
	out->topic_id = t->topic_id;
	out->partition_count = t->partition_count;
	out->group_id = t->group_id;
	out->encrypted = t->encrypted;
	out->max_message_bytes = t->max_message_bytes;
	out->segment_bytes = t->segment_bytes;
	out->retention_ms = t->retention_ms;
	out->settings_version = t->settings_version;
	out->ext_version = t->ext_version;
	out->ext_count = t->ext_count;
	memcpy(out->exts, t->exts, sizeof(out->exts));
	memcpy(out->name, t->name, sizeof(out->name));
	return true;
}

static rr_meta_topic_t *find_mut(rr_meta_t *m, uint32_t topic_id)
{
	for (size_t i = 0; i < m->topic_count; i++) {
		if (m->topics[i].topic_id == topic_id) {
			return &m->topics[i];
		}
	}

	return NULL;
}

static rr_status_t grow(rr_meta_t *m)
{
	if (m->topic_count < m->topic_cap) {
		return RR_OK;
	}

	size_t cap = m->topic_cap == 0 ? 8 : m->topic_cap * 2;
	rr_meta_topic_t *p = rr_realloc(RR_MEM_TXLOG, m->topics, cap * sizeof(*p));

	if (p == NULL) {
		return RR_ERR_NOMEM;
	}

	m->topics = p;
	m->topic_cap = cap;
	return RR_OK;
}

rr_status_t rr_meta_set_topic(rr_meta_t *m, uint32_t topic_id, uint64_t next_seq,
                              uint32_t partition_count, const uint64_t *next_offsets)
{
	if (partition_count == 0 || next_seq == 0 || next_offsets == NULL) {
		return RR_ERR_INVALID;
	}

	uint64_t *offsets = rr_alloc(RR_MEM_TXLOG, (size_t) partition_count * sizeof(uint64_t));
	uint64_t *active = rr_zalloc(RR_MEM_TXLOG, partition_count, sizeof(uint64_t));

	if (offsets == NULL || active == NULL) {
		rr_free(offsets);
		rr_free(active);

		return RR_ERR_NOMEM;
	}

	memcpy(offsets, next_offsets, (size_t) partition_count * sizeof(uint64_t));

	rr_meta_topic_t *t = find_mut(m, topic_id);

	if (t != NULL) {
		rr_free(t->next_offsets);
		rr_free(t->active_bytes);
	} else {
		rr_status_t st = grow(m);

		if (st != RR_OK) {
			rr_free(offsets);
			rr_free(active);
			return st;
		}

		t = &m->topics[m->topic_count++];
		memset(t, 0, sizeof(*t));
		t->topic_id = topic_id;
		t->first_seq = 1;
	}

	t->partition_count = partition_count;
	t->next_seq = next_seq;
	t->next_offsets = offsets;
	t->active_bytes = active;

	if (topic_id > m->topic_id_hwm) {
		m->topic_id_hwm = topic_id;
	}

	return RR_OK;
}

rr_status_t rr_meta_set_topic_active_bytes(rr_meta_t *m, uint32_t topic_id, const uint64_t *bytes,
                                           uint32_t count)
{
	rr_meta_topic_t *t = find_mut(m, topic_id);

	if (t == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	if (count != t->partition_count || bytes == NULL) {
		return RR_ERR_INVALID;
	}

	for (uint32_t i = 0; i < count; i++) {
		if (bytes[i] != 0 && bytes[i] < RR_FILE_HEADER_BYTES) {
			return RR_ERR_INVALID;
		}
	}

	memcpy(t->active_bytes, bytes, (size_t) count * sizeof(uint64_t));

	return RR_OK;
}

rr_status_t rr_meta_remove_topic(rr_meta_t *m, uint32_t topic_id)
{
	for (size_t i = 0; i < m->topic_count; i++) {
		if (m->topics[i].topic_id == topic_id) {
			rr_free(m->topics[i].next_offsets);
			rr_free(m->topics[i].active_bytes);
			memmove(&m->topics[i], &m->topics[i + 1],
			        (m->topic_count - i - 1) * sizeof(*m->topics));
			m->topic_count--;
			return RR_OK;
		}
	}

	return RR_ERR_NOT_FOUND;
}

rr_status_t rr_meta_set_topic_def(rr_meta_t *m, const rr_topic_def_t *def)
{
	rr_meta_topic_t *t = find_mut(m, def->topic_id);

	if (t == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	if (rr_topic_def_check(def) != RR_OK || t->partition_count != def->partition_count) {
		return RR_ERR_INVALID;
	}

	t->group_id = def->group_id;
	t->encrypted = def->encrypted;
	t->max_message_bytes = def->max_message_bytes;
	t->segment_bytes = def->segment_bytes;
	t->retention_ms = def->retention_ms;
	t->settings_version = def->settings_version;
	t->ext_version = def->ext_version;
	t->ext_count = def->ext_count;
	memcpy(t->exts, def->exts, sizeof(t->exts));
	memcpy(t->name, def->name, sizeof(t->name));
	return RR_OK;
}

rr_status_t rr_meta_set_topic_first_seq(rr_meta_t *m, uint32_t topic_id, uint64_t first_seq)
{
	rr_meta_topic_t *t = find_mut(m, topic_id);

	if (t == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	if (first_seq == 0) {
		return RR_ERR_INVALID;
	}

	t->first_seq = first_seq;
	return RR_OK;
}
