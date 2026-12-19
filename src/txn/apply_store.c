/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/mem.h"
#include "txn_store_internal.h"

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

void rr_apply_store_remove_topic(apply_store_t *s, uint32_t topic_id)
{
	size_t ti = rr_apply_store_find(s, topic_id);

	if (ti == SIZE_MAX) {
		return;
	}

	free_topic(&s->topics[ti]);

	for (size_t i = ti + 1; i < s->topic_count; i++) {
		s->topics[i - 1] = s->topics[i];
	}

	s->topic_count--;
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
