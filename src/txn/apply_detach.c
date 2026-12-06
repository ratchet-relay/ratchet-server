/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>

#include "ratchet/core/log.h"
#include "ratchet/format/detach_payload.h"
#include "txn_apply_internal.h"

rr_status_t rr_apply_detach_entry(rr_apply_t *a, const rr_txlog_entry_t *e)
{
	rr_detach_t d;

	if (rr_detach_decode(e->payload, e->payload_len, &d) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	size_t ti = rr_apply_find_topic(a, d.topic_id);

	if (ti == SIZE_MAX || d.part_count != a->topics[ti].part_count ||
	    d.first_seq > a->topics[ti].next_seq) {
		RR_LOG_WARN("detach at log index %llu ignored: unknown topic, partition count or sequence "
		            "(topic_id = %u)",
		            (unsigned long long) e->index, (unsigned) d.topic_id);
		return RR_OK;
	}

	apply_topic_t *t = &a->topics[ti];

	/* The first sequence goes up before any file goes: a reader below it is stopped first. */
	if (d.first_seq > atomic_load_explicit(&t->marks->first, memory_order_relaxed)) {
		atomic_store_explicit(&t->marks->first, d.first_seq, memory_order_release);
		rr_idset_set_floor(t->ids, d.first_seq);

		rr_apply_topic_trim_sealed(t, d.first_seq);

		if (rr_idset_prune(t->ids) != RR_OK) {
			RR_LOG_WARN("cannot shrink the id window (topic_id = %u)", (unsigned) d.topic_id);
		}
	}

	for (uint32_t p = 0; p < d.part_count && t->has_def && a->topic_ops.detach != NULL; p++) {
		if (d.floors[p] == 0) {
			continue;
		}

		rr_status_t st = a->topic_ops.detach(a->topic_ops.ctx, &t->def, p, d.floors[p]);

		if (st != RR_OK) {
			RR_LOG_WARN("cannot delete old topic segments, status %d (topic_id = %u, partition = "
			            "%u)",
			            (int) st, (unsigned) d.topic_id, (unsigned) p);
		}
	}

	a->visible_epoch++;
	return RR_OK;
}
