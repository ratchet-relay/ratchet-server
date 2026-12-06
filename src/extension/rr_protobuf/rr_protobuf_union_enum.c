/* SPDX-License-Identifier: AGPL-3.0-only */

#include "rr_protobuf_union_internal.h"

/* The index of number in the sorted numbers of the union enum, or the place to insert it. */
static uint32_t locate(const rr_pbu_enum_t *u, uint32_t number, bool *found)
{
	uint32_t lo = 0;
	uint32_t hi = u->count;

	while (lo < hi) {
		uint32_t mid = lo + (hi - lo) / 2;

		if (u->numbers[mid] < number) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}

	*found = lo < u->count && u->numbers[lo] == number;
	return lo;
}

static rr_pb_perr_t insert(rr_pbu_t *w, uint32_t ui, uint32_t at, uint16_t number, uint16_t mask)
{
	rr_pbu_enum_t *u = &w->enums[ui];

	if (u->count == u->cap) {
		void *numbers = u->numbers;
		void *masks = u->masks;
		uint32_t cap = u->cap;

		RR_PBU_TRY(
		    rr_pbu_grow(w->scratch, &numbers, &cap, sizeof(uint16_t), 4, RR_PB_MAX_ENUM_VALUES));
		cap = u->cap;
		RR_PBU_TRY(
		    rr_pbu_grow(w->scratch, &masks, &cap, sizeof(uint16_t), 4, RR_PB_MAX_ENUM_VALUES));
		u->numbers = numbers;
		u->masks = masks;
		u->cap = cap;
	}

	for (uint32_t i = u->count; i > at; i--) {
		u->numbers[i] = u->numbers[i - 1];
		u->masks[i] = u->masks[i - 1];
	}

	u->numbers[at] = number;
	u->masks[at] = mask;
	u->count++;
	return RR_PB_PERR_OK;
}

rr_pb_perr_t rr_pbu_merge_enum(rr_pbu_t *w, rr_pbu_pass_t *p, uint32_t ei, uint32_t ui)
{
	const rr_pb_cenum_t *e = &p->s->enums[ei];
	size_t before = w->bad;

	for (uint32_t i = 0; i < e->count; i++) {
		uint16_t number = e->numbers[i];
		bool found;

		if (rr_pbu_in_ranges(w->enums[ui].reserved, w->enums[ui].reserved_count, number)) {
			rr_pbu_viol(w, p, RR_PB_VIOL_RESERVED, e->name, number, true, 0, 0);
		}

		uint32_t at = locate(&w->enums[ui], number, &found);

		if (found) {
			w->enums[ui].masks[at] = (uint16_t) (w->enums[ui].masks[at] | p->bit);
		} else if (w->enums[ui].count >= RR_PB_MAX_ENUM_VALUES) {
			rr_pbu_viol(w, p, RR_PB_VIOL_LIMIT, e->name, number, true, 0, 0);
		} else {
			RR_PBU_TRY(insert(w, ui, at, number, p->bit));
		}
	}

	for (uint32_t i = 0; w->bad == before && i < w->enums[ui].count; i++) {
		uint16_t number = w->enums[ui].numbers[i];

		if ((w->enums[ui].masks[i] & p->bit) == 0 &&
		    !rr_pbu_in_ranges(e->reserved, e->reserved_count, number)) {
			rr_pbu_viol(w, p, RR_PB_VIOL_REMOVED, e->name, number, true, 0, 0);
		}
	}

	rr_pbu_enum_t *u = &w->enums[ui];

	return rr_pbu_add_ranges(w, &u->reserved, &u->reserved_count, &u->reserved_cap, e->reserved,
	                         e->reserved_count);
}
