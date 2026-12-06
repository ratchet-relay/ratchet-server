/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <string.h>

#include "ratchet/core/mem.h"
#include "ratchet/txn/standby.h"

struct rr_standby_list {
	rr_standby_t *rows;
	size_t count;
	size_t cap;
};

static int key_cmp(uint32_t topic_id, const char *name, const rr_standby_t *r)
{
	if (topic_id != r->topic_id) {
		return topic_id < r->topic_id ? -1 : 1;
	}

	return strcmp(name, r->name);
}

/* The first entry that is not before the subscription, or the first one that is after it. */
static size_t bound(const rr_standby_list_t *l, uint32_t topic_id, const char *name, bool after)
{
	size_t lo = 0;
	size_t hi = l->count;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		int c = key_cmp(topic_id, name, &l->rows[mid]);

		if (c > 0 || (after && c == 0)) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}

	return lo;
}

rr_status_t rr_standby_create(rr_standby_list_t **out)
{
	rr_standby_list_t *l = RR_NEW(RR_MEM_TXN, rr_standby_list_t);

	if (l == NULL) {
		return RR_ERR_NOMEM;
	}

	*out = l;
	return RR_OK;
}

void rr_standby_destroy(rr_standby_list_t *l)
{
	if (l != NULL) {
		rr_free(l->rows);
		rr_free(l);
	}
}

void rr_standby_clear(rr_standby_list_t *l)
{
	l->count = 0;
}

size_t rr_standby_count(const rr_standby_list_t *l)
{
	return l->count;
}

const rr_standby_t *rr_standby_at(const rr_standby_list_t *l, size_t i)
{
	return i < l->count ? &l->rows[i] : NULL;
}

static rr_status_t reserve(rr_standby_list_t *l, size_t count)
{
	if (count <= l->cap) {
		return RR_OK;
	}

	size_t cap = l->cap == 0 ? 16u : l->cap * 2u;

	while (cap < count) {
		cap *= 2u;
	}

	if (cap > RR_STANDBY_MAX) {
		cap = RR_STANDBY_MAX;
	}

	rr_standby_t *p = rr_realloc(RR_MEM_TXN, l->rows, cap * sizeof(*p));

	if (p == NULL) {
		return RR_ERR_NOMEM;
	}

	l->rows = p;
	l->cap = cap;
	return RR_OK;
}

/* Index of the entry of the subscription for this node and session, or SIZE_MAX. */
static size_t find(const rr_standby_list_t *l, uint32_t topic_id, const char *name, uint32_t node,
                   uint64_t session)
{
	size_t end = bound(l, topic_id, name, true);

	for (size_t i = bound(l, topic_id, name, false); i < end; i++) {
		if (l->rows[i].node == node && l->rows[i].session == session) {
			return i;
		}
	}

	return SIZE_MAX;
}

rr_status_t rr_standby_add(rr_standby_list_t *l, uint32_t topic_id, const char *name, uint32_t node,
                           uint64_t session)
{
	if (find(l, topic_id, name, node, session) != SIZE_MAX) {
		return RR_OK;
	}

	if (l->count >= RR_STANDBY_MAX) {
		return RR_ERR_LIMIT;
	}

	rr_status_t st = reserve(l, l->count + 1u);

	if (st != RR_OK) {
		return st;
	}

	size_t at = bound(l, topic_id, name, true);

	memmove(&l->rows[at + 1u], &l->rows[at], (l->count - at) * sizeof(*l->rows));
	memset(&l->rows[at], 0, sizeof(l->rows[at]));
	l->rows[at].topic_id = topic_id;
	l->rows[at].node = node;
	l->rows[at].session = session;
	strncpy(l->rows[at].name, name, RR_TOPIC_NAME_MAX - 1);
	l->count++;
	return RR_OK;
}

rr_status_t rr_standby_remove(rr_standby_list_t *l, uint32_t topic_id, const char *name,
                              uint32_t node, uint64_t session)
{
	size_t at = find(l, topic_id, name, node, session);

	if (at == SIZE_MAX) {
		return RR_ERR_NOT_FOUND;
	}

	memmove(&l->rows[at], &l->rows[at + 1u], (l->count - at - 1u) * sizeof(*l->rows));
	l->count--;
	return RR_OK;
}

rr_status_t rr_standby_touch(rr_standby_list_t *l, uint32_t topic_id, const char *name,
                             uint32_t node, uint64_t session, uint64_t now_us)
{
	size_t at = find(l, topic_id, name, node, session);

	if (at == SIZE_MAX) {
		return RR_ERR_NOT_FOUND;
	}

	l->rows[at].seen_us = now_us;
	return RR_OK;
}

bool rr_standby_contains(const rr_standby_list_t *l, uint32_t topic_id, const char *name,
                         uint32_t node, uint64_t session)
{
	return find(l, topic_id, name, node, session) != SIZE_MAX;
}

const rr_standby_t *rr_standby_first(const rr_standby_list_t *l, uint32_t topic_id,
                                     const char *name)
{
	size_t at = bound(l, topic_id, name, false);

	return at < l->count && key_cmp(topic_id, name, &l->rows[at]) == 0 ? &l->rows[at] : NULL;
}
