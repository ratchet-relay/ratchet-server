/* SPDX-License-Identifier: AGPL-3.0-only */

#include "txn_apply_internal.h"
#include "txn_writer_internal.h"

void rr_apply_writeback_set_bytes(rr_apply_t *a, uint64_t bytes)
{
	a->writeback_bytes = bytes;
}

rr_status_t rr_apply_writeback_all(rr_apply_t *a)
{
	if (a->broken) {
		return RR_ERR_IO;
	}

	if (a->writer_count > 0) {
		return rr_apply_writer_post(a, APPLY_WRUN_WRITEBACK, 0);
	}

	rr_status_t st = RR_OK;
	size_t topics = a->topic_ops.definitions_only ? 0 : a->topic_count;

	for (size_t t = 0; t < topics; t++) {
		for (uint32_t p = 0; p < a->topics[t].part_count; p++) {
			st = rr_segment_writeback(a->topics[t].parts[p].seg);

			if (st != RR_OK) {
				return st;
			}
		}
	}

	return RR_OK;
}
