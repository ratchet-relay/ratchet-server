/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/assert.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/drop_payload.h"
#include "txn_writer_internal.h"

/* The writers keep the topic's segments until they pass index. A failure breaks the apply. */
static rr_status_t remove_topic(rr_apply_t *a, size_t ti, uint64_t index, size_t aborted)
{
	apply_store_t *s = &a->store;
	size_t si = rr_apply_store_find(s, a->topics[ti].id);

	RR_ASSERT(si != SIZE_MAX);

	rr_status_t st = rr_apply_writer_drop(s, &s->topics[si], index);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot take a dropped topic from its writers, status %d, apply stopped "
		             "(topic_id = %u)",
		             (int) st, (unsigned) a->topics[ti].id);
		return st;
	}

	apply_topic_t gone = a->topics[ti];
	size_t cursors = rr_cursor_table_drop_topic(a->cursors, gone.id);
	size_t leases = rr_lease_table_drop_topic(a->leases, gone.id);
	size_t rules = rr_acl_table_drop_topic(a->acl, gone.def.name);

	memmove(&a->topics[ti], &a->topics[ti + 1], (a->topic_count - ti - 1) * sizeof(*a->topics));
	a->topic_count--;
	a->topics_epoch++;

	if (a->topic_ops.drop != NULL) {
		st = a->topic_ops.drop(a->topic_ops.ctx, &gone.def, index);

		if (st != RR_OK) {
			RR_LOG_WARN("cannot forget a dropped topic, status %d (topic_id = %u)", (int) st,
			            (unsigned) gone.id);
		}
	}

	if (s->writer_count == 0 && s->topic_ops.drop_files != NULL) {
		st = s->topic_ops.drop_files(s->topic_ops.ctx, &gone.def, index);

		if (st != RR_OK) {
			RR_LOG_WARN("cannot take away the files of a dropped topic, status %d (topic_id = %u)",
			            (int) st, (unsigned) gone.id);
		}
	}

	rr_apply_topic_free_ids(&gone);
	rr_free(gone.parts);
	rr_topic_marks_release(gone.marks);
	rr_apply_store_remove_topic(s, gone.id);
	rr_apply_topic_free_sealed(&gone);

	RR_LOG_INFO("topic dropped at log index %llu (topic_id = %u, prepared aborted = %zu, cursors = "
	            "%zu, leases = %zu, acl rules = %zu)",
	            (unsigned long long) index, (unsigned) gone.id, aborted, cursors, leases, rules);
	a->lease_epoch++;
	a->visible_epoch++;
	return RR_OK;
}

void rr_apply_topic_remove(rr_apply_t *a, uint32_t topic_id)
{
	size_t ti = rr_apply_find_topic(a, topic_id);

	if (ti == SIZE_MAX || !a->topics[ti].has_def) {
		return;
	}

	if (remove_topic(a, ti, a->applied_index, 0) != RR_OK) {
		RR_LOG_WARN("a removed group keeps a topic (topic_id = %u)", (unsigned) topic_id);
	}

	/* The group is deleted with its files, so a failed run does not stop it. */
	if (rr_apply_writers_drain(a) != RR_OK) {
		RR_LOG_WARN("a topic is removed after a failed run (topic_id = %u)", (unsigned) topic_id);
	}
}

rr_status_t rr_apply_drop_entry(rr_apply_t *a, const rr_txlog_entry_t *e)
{
	rr_drop_t d;

	if (rr_drop_decode(e->payload, e->payload_len, &d) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	size_t ti = rr_apply_find_topic(a, d.topic_id);

	if (ti == SIZE_MAX || !a->topics[ti].has_def || strcmp(a->topics[ti].def.name, d.name) != 0) {
		RR_LOG_WARN("topic drop at log index %llu ignored: unknown topic or another name "
		            "(topic_id = %u)",
		            (unsigned long long) e->index, (unsigned) d.topic_id);
		a->entry_refused = RR_ERR_NOT_FOUND;
		return RR_OK;
	}

	size_t aborted = 0;
	rr_status_t st = rr_apply_prepared_abort_topic(a, d.topic_id, a->last_commit_ts_us, &aborted);

	if (st != RR_OK) {
		return st;
	}

	const rr_meta_group_t *emptied = rr_apply_group_emptied(a, d.topic_id);

	st = remove_topic(a, ti, e->index, aborted);

	if (st != RR_OK) {
		return st;
	}

	if (emptied != NULL) {
		rr_apply_group_remove(a, emptied->id);
	}

	return RR_OK;
}
