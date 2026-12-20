/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/assert.h"
#include "ratchet/core/mem.h"
#include "txn_store_internal.h"

#define VIS_FIRST_CAP 4u

static rr_status_t grow(apply_store_topic_t *t)
{
	uint32_t cap = t->vis_cap == 0 ? VIS_FIRST_CAP : t->vis_cap * 2u;

	if (cap < t->vis_cap) {
		return RR_ERR_NOMEM;
	}

	apply_visible_t *vis = rr_alloc(RR_MEM_TXN, (size_t) cap * sizeof(*vis));

	if (vis == NULL) {
		return RR_ERR_NOMEM;
	}

	for (uint32_t i = 0; i < t->vis_count; i++) {
		vis[i] = t->vis[(t->vis_head + i) % t->vis_cap];
	}

	rr_free(t->vis);
	t->vis = vis;
	t->vis_head = 0;
	t->vis_cap = cap;
	return RR_OK;
}

rr_status_t rr_apply_visible_open(apply_store_topic_t *t, uint64_t end_seq, uint32_t runs,
                                  uint64_t *ticket)
{
	if (t->vis_count == t->vis_cap) {
		rr_status_t st = grow(t);

		if (st != RR_OK) {
			return st;
		}
	}

	apply_visible_t *v = &t->vis[(t->vis_head + t->vis_count) % t->vis_cap];

	v->end_seq = end_seq;
	v->runs = runs;
	*ticket = t->vis_ticket + t->vis_count;
	t->vis_count++;
	return RR_OK;
}

void rr_apply_visible_done(apply_store_t *s, apply_store_topic_t *t, uint64_t ticket)
{
	uint64_t at = ticket - t->vis_ticket;

	RR_ASSERT(at < t->vis_count);

	apply_visible_t *v = &t->vis[(t->vis_head + at) % t->vis_cap];

	RR_ASSERT(v->runs > 0);
	v->runs--;

	while (t->vis_count > 0 && t->vis[t->vis_head].runs == 0) {
		atomic_store_explicit(&t->marks->visible, t->vis[t->vis_head].end_seq,
		                      memory_order_release);
		atomic_store_explicit(&s->visible_epoch,
		                      atomic_load_explicit(&s->visible_epoch, memory_order_relaxed) + 1u,
		                      memory_order_release);
		t->vis_head = (t->vis_head + 1u) % t->vis_cap;
		t->vis_count--;
		t->vis_ticket++;
	}
}
