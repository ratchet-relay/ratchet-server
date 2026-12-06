/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "rr_protobuf_union_internal.h"

void *rr_pbu_take(const rr_pb_alloc_t *a, size_t count, size_t size)
{
	size_t total = (count == 0 ? 1 : count) * size;
	void *p = a->alloc(a->ctx, total);

	if (p != NULL) {
		memset(p, 0, total);
	}

	return p;
}

rr_pb_perr_t rr_pbu_grow(const rr_pb_alloc_t *a, void **mem, uint32_t *cap, size_t size,
                         uint32_t first, uint32_t max)
{
	uint32_t next = *cap == 0 ? first : *cap * 2;

	if (next > max) {
		next = max;
	}

	if (next <= *cap) {
		return RR_PB_PERR_LIMIT;
	}

	void *p = rr_pbu_take(a, next, size);

	if (p == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	if (*cap != 0) {
		memcpy(p, *mem, *cap * size);
	}

	*mem = p;
	*cap = next;
	return RR_PB_PERR_OK;
}

void rr_pbu_viol(rr_pbu_t *w, const rr_pbu_pass_t *p, rr_pb_viol_code_t code, rr_pb_str_t name,
                 uint16_t number, bool in_enum, uint8_t old_kind, uint8_t new_kind)
{
	rr_pb_viol_list_t *l = w->viol;

	w->bad++;

	if (l == NULL) {
		return;
	}

	l->total++;

	if (l->items != NULL && l->count < l->cap) {
		rr_pb_viol_t *v = &l->items[l->count++];

		v->code = code;
		v->name = name;
		v->number = number;
		v->slot = p->slot;
		v->in_enum = in_enum ? 1 : 0;
		v->old_kind = old_kind;
		v->new_kind = new_kind;
	}
}

bool rr_pbu_in_ranges(const rr_pb_crange_t *r, uint32_t n, uint32_t number)
{
	for (uint32_t i = 0; i < n; i++) {
		if (number >= r[i].lo && number <= r[i].hi) {
			return true;
		}
	}

	return false;
}

rr_pb_perr_t rr_pbu_add_ranges(rr_pbu_t *w, rr_pb_crange_t **mem, uint32_t *count, uint32_t *cap,
                               const rr_pb_crange_t *src, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		bool known = false;

		for (uint32_t k = 0; k < *count && !known; k++) {
			known = (*mem)[k].lo == src[i].lo && (*mem)[k].hi == src[i].hi;
		}

		if (known) {
			continue;
		}

		if (*count == *cap) {
			void *m = *mem;

			RR_PBU_TRY(rr_pbu_grow(w->scratch, &m, cap, sizeof(**mem), 4, UINT16_MAX));
			*mem = m;
		}

		(*mem)[(*count)++] = src[i];
	}

	return RR_PB_PERR_OK;
}

rr_pb_perr_t rr_pbu_new_msg(rr_pbu_t *w, uint32_t *idx)
{
	if (w->msg_count == w->msg_cap) {
		void *m = w->msgs;

		RR_PBU_TRY(rr_pbu_grow(w->scratch, &m, &w->msg_cap, sizeof(*w->msgs), 16, UINT16_MAX));
		w->msgs = m;
	}

	*idx = w->msg_count++;
	return RR_PB_PERR_OK;
}

static rr_pb_perr_t new_enum(rr_pbu_t *w, uint32_t *idx)
{
	if (w->enum_count == w->enum_cap) {
		void *m = w->enums;

		RR_PBU_TRY(rr_pbu_grow(w->scratch, &m, &w->enum_cap, sizeof(*w->enums), 8, UINT16_MAX));
		w->enums = m;
	}

	*idx = w->enum_count++;
	return RR_PB_PERR_OK;
}

rr_pb_perr_t rr_pbu_bind_msg(rr_pbu_t *w, rr_pbu_pass_t *p, uint32_t ni, uint32_t cand,
                             rr_pb_str_t site, uint16_t number, uint32_t *out)
{
	uint32_t mapped = p->mmap[ni];
	uint32_t u;

	*out = RR_PBU_NONE;

	if (mapped != 0) {
		if (cand != RR_PBU_NONE && cand != mapped - 1) {
			rr_pbu_viol(w, p, RR_PB_VIOL_TYPE_MERGE, site, number, false, 0, 0);
			return RR_PB_PERR_OK;
		}

		*out = mapped - 1;
		return RR_PB_PERR_OK;
	}

	if (cand == RR_PBU_NONE) {
		if (w->plain_count >= RR_PB_MAX_MESSAGES) {
			rr_pbu_viol(w, p, RR_PB_VIOL_LIMIT, site, number, false, 0, 0);
			return RR_PB_PERR_OK;
		}

		RR_PBU_TRY(rr_pbu_new_msg(w, &u));
		w->plain_count++;
	} else {
		u = cand;

		if (p->mclaim[u] != 0) {
			rr_pbu_viol(w, p, RR_PB_VIOL_TYPE_MERGE, site, number, false, 0, 0);
			return RR_PB_PERR_OK;
		}
	}

	p->mmap[ni] = (uint16_t) (u + 1);
	p->mclaim[u] = (uint16_t) (ni + 1);
	p->queue[p->tail++] = (uint16_t) ni;
	*out = u;
	return RR_PB_PERR_OK;
}

rr_pb_perr_t rr_pbu_bind_enum(rr_pbu_t *w, rr_pbu_pass_t *p, uint32_t ei, uint32_t cand,
                              rr_pb_str_t site, uint16_t number, uint32_t *out)
{
	uint32_t mapped = p->emap[ei];
	uint32_t u;

	*out = RR_PBU_NONE;

	if (mapped != 0) {
		if (cand != RR_PBU_NONE && cand != mapped - 1) {
			rr_pbu_viol(w, p, RR_PB_VIOL_TYPE_MERGE, site, number, false, 0, 0);
			return RR_PB_PERR_OK;
		}

		*out = mapped - 1;
		return RR_PB_PERR_OK;
	}

	if (cand == RR_PBU_NONE) {
		if (w->enum_count >= RR_PB_MAX_ENUMS) {
			rr_pbu_viol(w, p, RR_PB_VIOL_LIMIT, site, number, false, 0, 0);
			return RR_PB_PERR_OK;
		}

		RR_PBU_TRY(new_enum(w, &u));
	} else {
		u = cand;

		if (p->eclaim[u] != 0) {
			rr_pbu_viol(w, p, RR_PB_VIOL_TYPE_MERGE, site, number, false, 0, 0);
			return RR_PB_PERR_OK;
		}
	}

	p->emap[ei] = (uint16_t) (u + 1);
	p->eclaim[u] = (uint16_t) (ei + 1);
	*out = u;
	return rr_pbu_merge_enum(w, p, ei, u);
}

static rr_pb_perr_t run_pass(rr_pbu_t *w, const rr_pb_schema_t *s, uint8_t slot)
{
	const rr_pb_alloc_t *a = w->scratch;
	rr_pbu_pass_t p;
	size_t maps = 0;
	size_t fields = 0;

	memset(&p, 0, sizeof(p));
	p.s = s;
	p.slot = slot;
	p.bit = (uint16_t) (1u << slot);

	for (uint32_t i = 0; i < s->msg_count; i++) {
		fields += s->msgs[i].field_count;

		for (uint32_t k = 0; k < s->msgs[i].field_count; k++) {
			maps += s->msgs[i].fields[k].kind == RR_PB_K_MAP ? 1u : 0u;
		}
	}

	p.mmap = rr_pbu_take(a, s->msg_count, sizeof(uint16_t));
	p.emap = rr_pbu_take(a, s->enum_count, sizeof(uint16_t));
	p.mclaim = rr_pbu_take(a, w->msg_count + s->msg_count + maps, sizeof(uint16_t));
	p.eclaim = rr_pbu_take(a, w->enum_count + s->enum_count, sizeof(uint16_t));
	p.queue = rr_pbu_take(a, s->msg_count, sizeof(uint16_t));
	p.groups = rr_pbu_take(a, s->msg_count, sizeof(*p.groups));
	p.defer = rr_pbu_take(a, fields, sizeof(*p.defer));

	if (p.mmap == NULL || p.emap == NULL || p.mclaim == NULL || p.eclaim == NULL ||
	    p.queue == NULL || p.groups == NULL || p.defer == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	uint32_t root;

	RR_PBU_TRY(rr_pbu_bind_msg(w, &p, s->root, slot == 0 ? RR_PBU_NONE : 0, s->msgs[s->root].name,
	                           0, &root));

	for (;;) {
		while (p.head < p.tail) {
			uint32_t ni = p.queue[p.head++];

			RR_PBU_TRY(rr_pbu_merge_msg(w, &p, ni, (uint32_t) p.mmap[ni] - 1u));
		}

		if (p.dhead == p.dtail) {
			break;
		}

		uint32_t round_end = p.dtail;

		while (p.dhead < round_end) {
			RR_PBU_TRY(rr_pbu_add_deferred(w, &p, p.defer[p.dhead++]));
		}
	}

	return RR_PB_PERR_OK;
}

static rr_pb_perr_t finish_msg(const rr_pb_alloc_t *a, const rr_pbu_msg_t *src, rr_pb_vmsg_t *m)
{
	uint16_t count = (uint16_t) src->count;

	m->field_count = count;

	if (count == 0) {
		return RR_PB_PERR_OK;
	}

	m->fields = rr_pbu_take(a, count, sizeof(*m->fields));

	if (m->fields == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	memcpy(m->fields, src->fields, count * sizeof(*m->fields));

	for (uint16_t i = 0; i < count; i++) {
		m->fields[i].pos = (uint8_t) i;
	}

	m->max_number = m->fields[count - 1].number;

	if (m->max_number > 255) {
		return RR_PB_PERR_OK;
	}

	m->direct = rr_pbu_take(a, (size_t) m->max_number + 1, 1);

	if (m->direct == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	for (uint16_t i = 0; i < count; i++) {
		m->direct[m->fields[i].number] = (uint8_t) (i + 1);
	}

	return RR_PB_PERR_OK;
}

static rr_pb_perr_t finish_enum(const rr_pb_alloc_t *a, const rr_pbu_enum_t *src, rr_pb_venum_t *e)
{
	if (src->count == 0) {
		return RR_PB_PERR_OK;
	}

	e->numbers = rr_pbu_take(a, src->count, sizeof(uint16_t));
	e->masks = rr_pbu_take(a, src->count, sizeof(uint16_t));

	if (e->numbers == NULL || e->masks == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	memcpy(e->numbers, src->numbers, src->count * sizeof(uint16_t));
	memcpy(e->masks, src->masks, src->count * sizeof(uint16_t));
	e->count = (uint16_t) src->count;
	return RR_PB_PERR_OK;
}

static rr_pb_perr_t finish(const rr_pb_alloc_t *a, const rr_pbu_t *w, size_t versions,
                           rr_pb_vtable_t **out)
{
	rr_pb_vtable_t *t = rr_pbu_take(a, 1, sizeof(*t));

	if (t == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	t->msgs = rr_pbu_take(a, w->msg_count, sizeof(*t->msgs));

	if (t->msgs == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	if (w->enum_count != 0) {
		t->enums = rr_pbu_take(a, w->enum_count, sizeof(*t->enums));

		if (t->enums == NULL) {
			return RR_PB_PERR_NOMEM;
		}
	}

	t->msg_count = (uint16_t) w->msg_count;
	t->enum_count = (uint16_t) w->enum_count;
	t->root = 0;
	t->live = (uint16_t) ((1u << versions) - 1u);

	for (uint32_t i = 0; i < w->msg_count; i++) {
		RR_PBU_TRY(finish_msg(a, &w->msgs[i], &t->msgs[i]));
	}

	for (uint32_t i = 0; i < w->enum_count; i++) {
		RR_PBU_TRY(finish_enum(a, &w->enums[i], &t->enums[i]));
	}

	*out = t;
	return RR_PB_PERR_OK;
}

rr_pb_perr_t rr_pb_vtable_merge(const rr_pb_alloc_t *alloc, const rr_pb_alloc_t *scratch,
                                const rr_pb_schema_t *const *schemas, size_t count,
                                rr_pb_vtable_t **out, rr_pb_viol_list_t *viol)
{
	*out = NULL;

	if (viol != NULL) {
		viol->count = 0;
		viol->total = 0;
	}

	if (count == 0) {
		return RR_PB_PERR_SCHEMA;
	}

	if (count > RR_PB_MAX_VERSIONS) {
		return RR_PB_PERR_LIMIT;
	}

	for (size_t i = 0; i < count; i++) {
		if (schemas[i]->msg_count == 0 || schemas[i]->root >= schemas[i]->msg_count) {
			return RR_PB_PERR_SCHEMA;
		}
	}

	rr_pbu_t w;

	memset(&w, 0, sizeof(w));
	w.scratch = scratch;
	w.viol = viol;

	for (size_t i = 0; i < count; i++) {
		size_t before = w.bad;

		RR_PBU_TRY(run_pass(&w, schemas[i], (uint8_t) i));

		if (w.bad != before) {
			return RR_PB_PERR_COMPAT;
		}
	}

	return finish(alloc, &w, count, out);
}
