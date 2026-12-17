/* SPDX-License-Identifier: AGPL-3.0-only */

#include "txn_apply_internal.h"

rr_status_t rr_apply_sync(rr_apply_t *a, uint64_t *synced_index)
{
	rr_status_t st = rr_apply_writers_drain(a);

	if (st != RR_OK || a->broken) {
		return st != RR_OK ? st : RR_ERR_IO;
	}

	uint64_t applied = a->applied_index;
	size_t topics = a->topic_ops.definitions_only ? 0 : a->topic_count;

	for (size_t t = 0; t < topics; t++) {
		for (uint32_t p = 0; p < a->topics[t].part_count; p++) {
			st = rr_segment_sync(a->topics[t].parts[p].seg);

			if (st != RR_OK) {
				return st;
			}
		}
	}

	*synced_index = applied;
	return RR_OK;
}
