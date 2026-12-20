/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/mem.h"
#include "txn_apply_internal.h"
#include "txn_writer_internal.h"

void rr_apply_writeback_set_bytes(rr_apply_t *a, uint64_t bytes)
{
	atomic_store_explicit(&a->store.writeback_bytes, bytes, memory_order_release);
}

rr_status_t rr_apply_store_writeback(apply_store_t *s)
{
	if (s->writer_count > 0) {
		return rr_apply_writer_post(s, APPLY_WRUN_WRITEBACK, 0);
	}

	size_t topics = s->topic_ops.definitions_only ? 0 : s->topic_count;

	for (size_t t = 0; t < topics; t++) {
		for (uint32_t p = 0; p < s->topics[t].part_count; p++) {
			rr_status_t st = rr_segment_writeback(s->topics[t].parts[p].seg);

			if (st != RR_OK) {
				return st;
			}
		}
	}

	return RR_OK;
}

rr_status_t rr_apply_writeback_all(rr_apply_t *a)
{
	apply_store_t *s = &a->store;

	if (rr_apply_stopped(a)) {
		return RR_ERR_IO;
	}

	if (!s->running) {
		return rr_apply_store_writeback(s);
	}

	apply_directive_t *d = rr_zalloc(RR_MEM_TXN, 1, sizeof(*d));

	if (d == NULL) {
		return RR_ERR_NOMEM;
	}

	d->index = a->applied_index;
	d->kind = (uint8_t) APPLY_DIRECT_WRITEBACK;
	rr_apply_store_direct(s, d);
	rr_apply_store_kick(s);
	return RR_OK;
}
