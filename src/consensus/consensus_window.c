/* SPDX-License-Identifier: AGPL-3.0-only */

#include "consensus_internal.h"
#include "ratchet/core/mem.h"

#define WINDOW_MIN_CAP 64u

void rr_cons_window_init(rr_cons_window_t *w, uint64_t base)
{
	w->slots = NULL;
	w->cap = 0;
	w->head = 0;
	w->count = 0;
	w->base = base;
	w->bytes = 0;
}

void rr_cons_window_reset(rr_cons_window_t *w, uint64_t base)
{
	for (size_t i = 0; i < w->count; i++) {
		raft_entry_release(w->slots[(w->head + i) & (w->cap - 1)]);
	}

	w->head = 0;
	w->count = 0;
	w->base = base;
	w->bytes = 0;
}

void rr_cons_window_free(rr_cons_window_t *w)
{
	rr_cons_window_reset(w, 0);
	rr_free(w->slots);
	w->slots = NULL;
	w->cap = 0;
}

static rr_status_t window_grow(rr_cons_window_t *w)
{
	size_t cap = w->cap == 0 ? WINDOW_MIN_CAP : w->cap * 2;
	raft_entry_t **slots = rr_alloc(RR_MEM_CONSENSUS, cap * sizeof(*slots));

	if (slots == NULL) {
		return RR_ERR_NOMEM;
	}

	for (size_t i = 0; i < w->count; i++) {
		slots[i] = w->slots[(w->head + i) & (w->cap - 1)];
	}

	rr_free(w->slots);
	w->slots = slots;
	w->cap = cap;
	w->head = 0;

	return RR_OK;
}

rr_status_t rr_cons_window_push(rr_cons_window_t *w, raft_entry_t *e)
{
	if (w->count == w->cap) {
		rr_status_t st = window_grow(w);

		if (st != RR_OK) {
			return st;
		}
	}

	raft_entry_hold(e);
	w->slots[(w->head + w->count) & (w->cap - 1)] = e;
	w->count++;
	w->bytes += e->data_len;

	return RR_OK;
}

uint64_t rr_cons_window_last(const rr_cons_window_t *w)
{
	return w->base + w->count;
}

raft_entry_t *rr_cons_window_get(const rr_cons_window_t *w, uint64_t idx)
{
	if (idx <= w->base || idx > w->base + w->count) {
		return NULL;
	}

	return w->slots[(w->head + (size_t) (idx - w->base - 1)) & (w->cap - 1)];
}

void rr_cons_window_pop_from(rr_cons_window_t *w, uint64_t from)
{
	if (from <= w->base) {
		from = w->base + 1;
	}

	while (w->count > 0 && w->base + w->count >= from) {
		w->count--;

		raft_entry_t *e = w->slots[(w->head + w->count) & (w->cap - 1)];

		w->bytes -= e->data_len;
		raft_entry_release(e);
	}
}

void rr_cons_window_trim(rr_cons_window_t *w, uint64_t upto)
{
	while (w->count > 1 && w->base < upto) {
		w->bytes -= w->slots[w->head]->data_len;
		raft_entry_release(w->slots[w->head]);
		w->head = (w->head + 1) & (w->cap - 1);
		w->count--;
		w->base++;
	}
}
