/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <string.h>

#include "ratchet/core/mem.h"
#include "ratchet/txn/lease.h"

struct rr_lease_table {
	rr_lease_t *rows;
	size_t count;
	size_t cap;
};

static int row_cmp(uint32_t topic_id, const char *name, const rr_lease_t *r)
{
	if (topic_id != r->topic_id) {
		return topic_id < r->topic_id ? -1 : 1;
	}

	return strcmp(name, r->name);
}

/* Index of the row, or where it would go. *found tells which. */
static size_t search(const rr_lease_table_t *t, uint32_t topic_id, const char *name, bool *found)
{
	size_t lo = 0;
	size_t hi = t->count;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		int c = row_cmp(topic_id, name, &t->rows[mid]);

		if (c == 0) {
			*found = true;
			return mid;
		}

		if (c > 0) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}

	*found = false;
	return lo;
}

rr_status_t rr_lease_table_create(rr_lease_table_t **out)
{
	rr_lease_table_t *t = RR_NEW(RR_MEM_TXN, rr_lease_table_t);

	if (t == NULL) {
		return RR_ERR_NOMEM;
	}

	*out = t;
	return RR_OK;
}

void rr_lease_table_destroy(rr_lease_table_t *t)
{
	if (t != NULL) {
		rr_free(t->rows);
		rr_free(t);
	}
}

size_t rr_lease_table_count(const rr_lease_table_t *t)
{
	return t->count;
}

const rr_lease_t *rr_lease_table_row(const rr_lease_table_t *t, size_t i)
{
	return i < t->count ? &t->rows[i] : NULL;
}

const rr_lease_t *rr_lease_table_rows(const rr_lease_table_t *t)
{
	return t->rows;
}

const rr_lease_t *rr_lease_table_find(const rr_lease_table_t *t, uint32_t topic_id,
                                      const char *name)
{
	bool found = false;
	size_t at = search(t, topic_id, name, &found);

	return found ? &t->rows[at] : NULL;
}

static rr_status_t reserve(rr_lease_table_t *t, size_t count)
{
	if (count <= t->cap) {
		return RR_OK;
	}

	size_t cap = t->cap == 0 ? 16u : t->cap * 2u;

	while (cap < count) {
		cap *= 2u;
	}

	if (cap > RR_LEASE_ROWS_MAX) {
		cap = RR_LEASE_ROWS_MAX;
	}

	rr_lease_t *p = rr_realloc(RR_MEM_TXN, t->rows, cap * sizeof(*p));

	if (p == NULL) {
		return RR_ERR_NOMEM;
	}

	t->rows = p;
	t->cap = cap;
	return RR_OK;
}

rr_status_t rr_lease_table_load(rr_lease_table_t *t, const rr_lease_t *rows, size_t count)
{
	if (count > RR_LEASE_ROWS_MAX || (count > 0 && rows == NULL)) {
		return RR_ERR_CORRUPT;
	}

	for (size_t i = 0; i < count; i++) {
		if (rows[i].topic_id == 0 || !rr_topic_name_valid(rows[i].name) ||
		    rows[i].owner_node == 0 || rows[i].owner_session == 0 ||
		    (i > 0 && row_cmp(rows[i].topic_id, rows[i].name, &rows[i - 1]) <= 0)) {
			return RR_ERR_CORRUPT;
		}
	}

	rr_status_t st = reserve(t, count);

	if (st != RR_OK) {
		return st;
	}

	if (count > 0) {
		memcpy(t->rows, rows, count * sizeof(*rows));
	}

	t->count = count;
	return RR_OK;
}

size_t rr_lease_table_count_topic(const rr_lease_table_t *t, uint32_t topic_id)
{
	size_t n = 0;

	for (size_t i = 0; i < t->count; i++) {
		n += t->rows[i].topic_id == topic_id ? 1u : 0u;
	}

	return n;
}

size_t rr_lease_table_drop_topic(rr_lease_table_t *t, uint32_t topic_id)
{
	size_t kept = 0;

	for (size_t i = 0; i < t->count; i++) {
		if (t->rows[i].topic_id != topic_id) {
			t->rows[kept++] = t->rows[i];
		}
	}

	size_t removed = t->count - kept;

	t->count = kept;
	return removed;
}

rr_status_t rr_lease_table_assign(rr_lease_table_t *t, uint32_t topic_id, const char *name,
                                  uint32_t owner_node, uint64_t owner_session)
{
	bool found = false;
	size_t at = search(t, topic_id, name, &found);

	if (!found) {
		if (t->count >= RR_LEASE_ROWS_MAX) {
			return RR_ERR_LIMIT;
		}

		rr_status_t st = reserve(t, t->count + 1u);

		if (st != RR_OK) {
			return st;
		}

		memmove(&t->rows[at + 1u], &t->rows[at], (t->count - at) * sizeof(*t->rows));
		memset(&t->rows[at], 0, sizeof(t->rows[at]));
		t->rows[at].topic_id = topic_id;
		strncpy(t->rows[at].name, name, RR_TOPIC_NAME_MAX - 1);
		t->count++;
	}

	t->rows[at].owner_node = owner_node;
	t->rows[at].owner_session = owner_session;
	return RR_OK;
}

rr_status_t rr_lease_table_release(rr_lease_table_t *t, uint32_t topic_id, const char *name,
                                   uint32_t owner_node, uint64_t owner_session)
{
	bool found = false;
	size_t at = search(t, topic_id, name, &found);

	if (!found) {
		return RR_ERR_NOT_FOUND;
	}

	if (t->rows[at].owner_node != owner_node || t->rows[at].owner_session != owner_session) {
		return RR_ERR_CONFLICT;
	}

	memmove(&t->rows[at], &t->rows[at + 1u], (t->count - at - 1u) * sizeof(*t->rows));
	t->count--;
	return RR_OK;
}
