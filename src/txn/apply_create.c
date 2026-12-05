#include <stdint.h>
#include <string.h>

#include "ratchet/core/limits.h"
#include "ratchet/core/mem.h"
#include "txn_apply_internal.h"

rr_status_t rr_apply_create(uint64_t applied_index, rr_apply_t **out)
{
	rr_apply_t *a = RR_NEW(RR_MEM_TXN, rr_apply_t);

	if (a == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_status_t st = rr_acl_table_create(&a->acl);

	if (st == RR_OK) {
		st = rr_cursor_table_create(&a->cursors);
	}

	if (st == RR_OK) {
		st = rr_lease_table_create(&a->leases);
	}

	if (st != RR_OK) {
		rr_acl_table_destroy(a->acl);
		rr_cursor_table_destroy(a->cursors);
		rr_lease_table_destroy(a->leases);
		rr_free(a);
		return st;
	}

	a->applied_index = applied_index;
	a->group_id_hwm = RR_GROUP_DEFAULT_ID;
	*out = a;
	return RR_OK;
}

void rr_apply_destroy(rr_apply_t *a)
{
	if (a == NULL) {
		return;
	}

	for (size_t i = 0; i < a->topic_count; i++) {
		rr_free(a->topics[i].parts);
		rr_idset_destroy(a->topics[i].ids);
		rr_apply_topic_free_sealed(&a->topics[i]);
		rr_free(a->topics[i].visible);
		rr_free(a->topics[i].first_seq);
	}

	for (size_t i = 0; i < a->retired_count; i++) {
		rr_free(a->retired[i]);
	}

	rr_free(a->retired);
	rr_free(a->results);
	rr_apply_prepared_free(a);
	rr_acl_table_destroy(a->acl);
	rr_cursor_table_destroy(a->cursors);
	rr_lease_table_destroy(a->leases);
	rr_free(a->topics);
	rr_free(a->groups);
	rr_free(a->slots);
	rr_free(a->views);
	rr_free(a);
}

size_t rr_apply_find_topic(const rr_apply_t *a, uint32_t topic_id)
{
	size_t lo = 0;
	size_t hi = a->topic_count;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;

		if (a->topics[mid].id == topic_id) {
			return mid;
		}

		if (a->topics[mid].id < topic_id) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}

	return SIZE_MAX;
}

static rr_status_t window_message(void *ctx, uint64_t seq, const uint8_t *id)
{
	apply_topic_t *w = ctx;
	rr_status_t st = rr_idset_add(w->ids, id, seq, 0);

	return st == RR_ERR_EXISTS ? RR_OK : st;
}

static rr_status_t window_sealed(void *ctx, rr_idindex_t *index)
{
	rr_status_t st = rr_apply_topic_add_sealed(ctx, index);

	if (st != RR_OK) {
		rr_idindex_close(index);
	}

	return st;
}

/*
 * Fill the duplicate window from the files: the ids of the open files go to the memory set, the
 * sealed files are opened as indexes. w holds the result until the topic is in the table.
 */
static rr_status_t fill_window(const rr_apply_t *a, const rr_apply_topic_t *t, apply_topic_t *w)
{
	uint64_t first = t->first_seq == 0 ? 1u : t->first_seq;

	rr_idset_set_floor(w->ids, first);

	if (t->def == NULL || a->topic_ops.scan_ids == NULL || t->next_seq <= first) {
		return RR_OK;
	}

	rr_apply_id_sink_t sink = {window_message, window_sealed, w};

	return a->topic_ops.scan_ids(a->topic_ops.ctx, t->def, first, t->next_seq, &sink);
}

rr_status_t rr_apply_add_topic(rr_apply_t *a, const rr_apply_topic_t *t)
{
	if (t->partition_count == 0 || t->segments == NULL || t->next_seq == 0 ||
	    rr_apply_find_topic(a, t->topic_id) != SIZE_MAX) {
		return RR_ERR_INVALID;
	}

	bool files = !a->topic_ops.definitions_only;

	for (uint32_t p = 0; p < t->partition_count && files; p++) {
		if (t->segments[p] == NULL) {
			return RR_ERR_INVALID;
		}
	}

	apply_part_t *parts = rr_zalloc(RR_MEM_TXN, t->partition_count, sizeof(*parts));
	_Atomic uint64_t *visible = rr_zalloc(RR_MEM_TXN, 1, sizeof(*visible));
	_Atomic uint64_t *first = rr_zalloc(RR_MEM_TXN, 1, sizeof(*first));

	if (parts == NULL || visible == NULL || first == NULL) {
		rr_free(parts);
		rr_free(visible);
		rr_free(first);
		return RR_ERR_NOMEM;
	}

	apply_topic_t window = {0};
	rr_status_t st = files ? rr_idset_create(&window.ids) : RR_OK;

	if (st == RR_OK && files) {
		st = fill_window(a, t, &window);
	}

	apply_topic_t *topics =
	    st == RR_OK ? rr_realloc(RR_MEM_TXN, a->topics, (a->topic_count + 1) * sizeof(*topics))
		            : NULL;

	if (topics == NULL) {
		rr_idset_destroy(window.ids);
		rr_apply_topic_free_sealed(&window);
		rr_free(parts);
		rr_free(visible);
		rr_free(first);
		return st != RR_OK ? st : RR_ERR_NOMEM;
	}

	for (uint32_t p = 0; p < t->partition_count; p++) {
		parts[p].seg = t->segments[p];
		parts[p].next_offset = t->next_offsets != NULL ? t->next_offsets[p] : 0;
	}

	size_t at = a->topic_count;

	while (at > 0 && topics[at - 1].id > t->topic_id) {
		topics[at] = topics[at - 1];
		at--;
	}

	topics[at].id = t->topic_id;
	topics[at].part_count = t->partition_count;
	topics[at].next_seq = t->next_seq;
	atomic_store_explicit(visible, t->next_seq, memory_order_release);
	topics[at].visible = visible;
	atomic_store_explicit(first, t->first_seq == 0 ? 1u : t->first_seq, memory_order_release);
	topics[at].first_seq = first;
	topics[at].parts = parts;
	topics[at].ids = window.ids;
	topics[at].sealed = window.sealed;
	topics[at].sealed_count = window.sealed_count;
	topics[at].sealed_cap = window.sealed_cap;
	topics[at].has_def = t->def != NULL;
	atomic_store_explicit(&topics[at].ext_failed, 0, memory_order_relaxed);

	if (t->def != NULL) {
		topics[at].def = *t->def;
	}

	a->topics = topics;
	a->topic_count++;

	if (t->topic_id > a->topic_id_hwm) {
		a->topic_id_hwm = t->topic_id;
	}

	return RR_OK;
}

uint64_t rr_apply_applied_index(const rr_apply_t *a)
{
	return a->applied_index;
}

rr_status_t rr_apply_topic_next_seq(const rr_apply_t *a, uint32_t topic_id, uint64_t *seq)
{
	size_t i = rr_apply_find_topic(a, topic_id);

	if (i == SIZE_MAX) {
		return RR_ERR_NOT_FOUND;
	}

	*seq = a->topics[i].next_seq;
	return RR_OK;
}

uint64_t rr_apply_visible_epoch(const rr_apply_t *a)
{
	return a->visible_epoch;
}

const _Atomic uint64_t *rr_apply_topic_visible(const rr_apply_t *a, uint32_t topic_id)
{
	size_t i = rr_apply_find_topic(a, topic_id);

	return i == SIZE_MAX ? NULL : a->topics[i].visible;
}

const _Atomic uint64_t *rr_apply_topic_first(const rr_apply_t *a, uint32_t topic_id)
{
	size_t i = rr_apply_find_topic(a, topic_id);

	return i == SIZE_MAX ? NULL : a->topics[i].first_seq;
}

size_t rr_apply_topic_count(const rr_apply_t *a)
{
	return a->topic_count;
}

uint32_t rr_apply_topic_id_at(const rr_apply_t *a, size_t index)
{
	return index < a->topic_count ? a->topics[index].id : 0;
}

rr_status_t rr_apply_topic_def(const rr_apply_t *a, uint32_t topic_id, rr_topic_def_t *out)
{
	size_t i = rr_apply_find_topic(a, topic_id);

	if (i == SIZE_MAX || !a->topics[i].has_def) {
		return RR_ERR_NOT_FOUND;
	}

	*out = a->topics[i].def;
	return RR_OK;
}

bool rr_apply_has_topic(const rr_apply_t *a, uint32_t topic_id)
{
	return rr_apply_find_topic(a, topic_id) != SIZE_MAX;
}

rr_status_t rr_apply_topic_group(const rr_apply_t *a, uint32_t topic_id, uint32_t *group_id)
{
	size_t i = rr_apply_find_topic(a, topic_id);

	if (i == SIZE_MAX || !a->topics[i].has_def) {
		return RR_ERR_NOT_FOUND;
	}

	*group_id = a->topics[i].def.group_id;
	return RR_OK;
}

rr_status_t rr_apply_topic_max_message(const rr_apply_t *a, uint32_t topic_id, uint32_t *max)
{
	size_t i = rr_apply_find_topic(a, topic_id);

	if (i == SIZE_MAX) {
		return RR_ERR_NOT_FOUND;
	}

	*max = a->topics[i].has_def ? a->topics[i].def.max_message_bytes : RR_MESSAGE_HARD_MAX_BYTES;
	return RR_OK;
}

rr_status_t rr_apply_scratch_reserve(rr_apply_t *a, size_t count)
{
	if (count <= a->scratch_cap) {
		return RR_OK;
	}

	size_t cap = a->scratch_cap * 2 > count ? a->scratch_cap * 2 : count;
	apply_slot_t *slots = rr_realloc(RR_MEM_TXN, a->slots, cap * sizeof(*slots));

	if (slots == NULL) {
		return RR_ERR_NOMEM;
	}

	a->slots = slots;

	rr_message_view_t *views = rr_realloc(RR_MEM_TXN, a->views, cap * sizeof(*views));

	if (views == NULL) {
		return RR_ERR_NOMEM;
	}

	a->views = views;
	a->scratch_cap = cap;
	return RR_OK;
}
