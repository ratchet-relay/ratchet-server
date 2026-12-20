/* SPDX-License-Identifier: AGPL-3.0-only */

#include "txn_apply_internal.h"

rr_status_t rr_apply_sync(rr_apply_t *a, uint64_t *synced_index)
{
	if (a->store.running) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_apply_writers_drain(a);

	const apply_store_t *s = &a->store;

	if (st != RR_OK || rr_apply_stopped(a)) {
		return st != RR_OK ? st : RR_ERR_IO;
	}

	uint64_t applied = a->applied_index;
	size_t topics = s->topic_ops.definitions_only ? 0 : s->topic_count;

	for (size_t t = 0; t < topics; t++) {
		for (uint32_t p = 0; p < s->topics[t].part_count; p++) {
			st = rr_segment_sync(s->topics[t].parts[p].seg);

			if (st != RR_OK) {
				return st;
			}
		}
	}

	*synced_index = applied;
	return RR_OK;
}
