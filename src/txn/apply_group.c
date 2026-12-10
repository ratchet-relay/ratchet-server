/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/mem.h"
#include "txn_apply_internal.h"

size_t rr_apply_group_count(const rr_apply_t *a)
{
	return a->group_count;
}

const rr_meta_group_t *rr_apply_group_at(const rr_apply_t *a, size_t i)
{
	return i < a->group_count ? &a->groups[i] : NULL;
}

rr_status_t rr_apply_group_find(const rr_apply_t *a, const char *name, uint32_t *id)
{
	for (size_t i = 0; i < a->group_count; i++) {
		if (strcmp(a->groups[i].name, name) == 0) {
			*id = a->groups[i].id;
			return RR_OK;
		}
	}

	return RR_ERR_NOT_FOUND;
}

uint32_t rr_apply_group_next_id(const rr_apply_t *a)
{
	return a->group_id_hwm == UINT32_MAX || a->group_count >= RR_META_GROUPS_MAX
	           ? 0
			   : a->group_id_hwm + 1u;
}

bool rr_apply_group_fits(const rr_apply_t *a, uint32_t id, const char *new_name)
{
	uint32_t other = 0;

	if (new_name[0] != '\0') {
		return id > a->group_id_hwm && a->group_count < RR_META_GROUPS_MAX &&
		       rr_apply_group_find(a, new_name, &other) != RR_OK;
	}

	for (size_t i = 0; i < a->group_count; i++) {
		if (a->groups[i].id == id) {
			return true;
		}
	}

	return id == RR_GROUP_DEFAULT_ID;
}

rr_status_t rr_apply_group_seed_default(rr_apply_t *a)
{
	if (rr_apply_group_row(a, RR_GROUP_DEFAULT_ID) != NULL) {
		return RR_OK;
	}

	rr_meta_group_t *g =
	    rr_realloc(RR_MEM_TXN, a->groups, (a->group_count + 1) * sizeof(*a->groups));

	if (g == NULL) {
		return RR_ERR_NOMEM;
	}

	/* The rows are in id order and the default group has the lowest id. */
	memmove(&g[1], &g[0], a->group_count * sizeof(*g));
	memset(&g[0], 0, sizeof(g[0]));
	g[0].id = RR_GROUP_DEFAULT_ID;
	g[0].place.flags = RR_GROUP_FLAG_ALL_NODES;
	memcpy(g[0].name, RR_GROUP_DEFAULT_NAME, sizeof(RR_GROUP_DEFAULT_NAME));
	a->groups = g;
	a->group_count++;
	return RR_OK;
}

rr_status_t rr_apply_group_add(rr_apply_t *a, const rr_meta_group_t *row)
{
	rr_meta_group_t *g =
	    rr_realloc(RR_MEM_TXN, a->groups, (a->group_count + 1) * sizeof(*a->groups));

	if (g == NULL) {
		return RR_ERR_NOMEM;
	}

	a->groups = g;
	g[a->group_count++] = *row;
	a->group_id_hwm = row->id;
	return RR_OK;
}

const rr_meta_group_t *rr_apply_group_row(const rr_apply_t *a, uint32_t id)
{
	for (size_t i = 0; i < a->group_count; i++) {
		if (a->groups[i].id == id) {
			return &a->groups[i];
		}
	}

	return NULL;
}

const rr_meta_group_t *rr_apply_group_emptied(const rr_apply_t *a, uint32_t topic_id)
{
	const rr_meta_group_t *found = NULL;
	uint32_t id = 0;

	if (rr_apply_topic_group(a, topic_id, &id) != RR_OK || id == RR_GROUP_DEFAULT_ID) {
		return NULL;
	}

	for (size_t i = 0; i < a->topic_count; i++) {
		if (a->topics[i].id != topic_id && a->topics[i].has_def &&
		    a->topics[i].def.group_id == id) {
			return NULL;
		}
	}

	for (size_t i = 0; i < a->group_count; i++) {
		found = a->groups[i].id == id ? &a->groups[i] : found;
	}

	return found;
}

void rr_apply_group_remove(rr_apply_t *a, uint32_t id)
{
	for (size_t i = 0; i < a->group_count; i++) {
		if (a->groups[i].id == id) {
			memmove(&a->groups[i], &a->groups[i + 1],
			        (a->group_count - i - 1) * sizeof(*a->groups));
			a->group_count--;
			return;
		}
	}
}

bool rr_apply_group_deleted(const rr_apply_t *a, uint32_t id)
{
	return id > RR_GROUP_DEFAULT_ID && id <= a->group_id_hwm && !rr_apply_group_fits(a, id, "");
}

rr_status_t rr_apply_group_load(rr_apply_t *a, const rr_meta_t *m)
{
	rr_status_t st = RR_OK;

	for (size_t i = 0; i < m->group_count && st == RR_OK; i++) {
		st = rr_apply_group_add(a, &m->groups[i]);
	}

	a->group_id_hwm = m->group_id_hwm;
	return st == RR_OK ? rr_apply_members_load(a, m) : st;
}
