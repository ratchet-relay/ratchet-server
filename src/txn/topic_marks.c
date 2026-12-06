/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/txn/topic_marks.h"

#include "ratchet/core/mem.h"

rr_topic_marks_t *rr_topic_marks_create(uint64_t visible, uint64_t first)
{
	rr_topic_marks_t *m = RR_NEW(RR_MEM_TXN, rr_topic_marks_t);

	if (m != NULL) {
		atomic_init(&m->visible, visible);
		atomic_init(&m->first, first);
		atomic_init(&m->refs, 1u);
	}

	return m;
}

void rr_topic_marks_retain(rr_topic_marks_t *m)
{
	atomic_fetch_add_explicit(&m->refs, 1u, memory_order_relaxed);
}

void rr_topic_marks_release(rr_topic_marks_t *m)
{
	if (m != NULL && atomic_fetch_sub_explicit(&m->refs, 1u, memory_order_acq_rel) == 1u) {
		rr_free(m);
	}
}
