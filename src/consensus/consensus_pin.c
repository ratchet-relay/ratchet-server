/* SPDX-License-Identifier: AGPL-3.0-only */

#include "consensus_internal.h"
#include "ratchet/core/mem.h"

#define PINS_MIN_CAP 64u

void rr_cons_pins_init(rr_cons_pins_t *p)
{
	p->slots = NULL;
	p->cap = 0;
	p->head = 0;
	p->count = 0;
	p->bytes = 0;
}

void rr_cons_pins_free(rr_cons_pins_t *p)
{
	rr_cons_pins_release_upto(p, UINT64_MAX);
	rr_free(p->slots);
	rr_cons_pins_init(p);
}

static rr_status_t pins_grow(rr_cons_pins_t *p)
{
	size_t cap = p->cap == 0 ? PINS_MIN_CAP : p->cap * 2;
	rr_cons_pin_t *slots = rr_alloc(RR_MEM_CONSENSUS, cap * sizeof(*slots));

	if (slots == NULL) {
		return RR_ERR_NOMEM;
	}

	for (size_t i = 0; i < p->count; i++) {
		slots[i] = p->slots[(p->head + i) & (p->cap - 1)];
	}

	rr_free(p->slots);
	p->slots = slots;
	p->cap = cap;
	p->head = 0;

	return RR_OK;
}

rr_status_t rr_cons_pin_push(rr_cons_pins_t *p, raft_entry_t *e, uint64_t index)
{
	if (p->count == p->cap) {
		rr_status_t st = pins_grow(p);

		if (st != RR_OK) {
			return st;
		}
	}

	raft_entry_hold(e);
	p->slots[(p->head + p->count) & (p->cap - 1)] = (rr_cons_pin_t) {.e = e, .index = index};
	p->count++;
	p->bytes += e->data_len;

	return RR_OK;
}

void rr_cons_pins_release_upto(rr_cons_pins_t *p, uint64_t index)
{
	while (p->count > 0 && p->slots[p->head].index <= index) {
		raft_entry_t *e = p->slots[p->head].e;

		p->bytes -= e->data_len;
		raft_entry_release(e);
		p->head = (p->head + 1) & (p->cap - 1);
		p->count--;
	}
}

bool rr_cons_pins_room(const rr_cons_pins_t *p, uint64_t budget, uint64_t bytes)
{
	return p->count == 0 || p->bytes + bytes <= budget;
}
