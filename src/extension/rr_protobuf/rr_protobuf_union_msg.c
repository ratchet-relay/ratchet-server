/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "rr_protobuf_union_internal.h"

#define NO_GROUP RR_PBU_NO_GROUP

typedef rr_pbu_groups_t groups_t;

static rr_pb_vfield_t *find(const rr_pbu_msg_t *m, uint32_t number)
{
	uint32_t lo = 0;
	uint32_t hi = m->count;

	while (lo < hi) {
		uint32_t mid = lo + (hi - lo) / 2;

		if (m->fields[mid].number == number) {
			return &m->fields[mid];
		}

		if (m->fields[mid].number < number) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}

	return NULL;
}

static uint8_t norm_kind(const rr_pb_vfield_t *f)
{
	return (f->flags & RR_PB_FIELD_MAP) != 0 ? (uint8_t) RR_PB_K_MAP : f->kind;
}

static rr_pb_perr_t insert(rr_pbu_t *w, uint32_t ui, const rr_pb_vfield_t *vf)
{
	rr_pbu_msg_t *m = &w->msgs[ui];

	if (m->count >= RR_PB_MAX_FIELDS) {
		return RR_PB_PERR_LIMIT;
	}

	if (m->count == m->cap) {
		void *mem = m->fields;

		RR_PBU_TRY(rr_pbu_grow(w->scratch, &mem, &m->cap, sizeof(*m->fields), 4, RR_PB_MAX_FIELDS));
		m->fields = mem;
	}

	uint32_t at = m->count;

	while (at > 0 && m->fields[at - 1].number > vf->number) {
		m->fields[at] = m->fields[at - 1];
		at--;
	}

	m->fields[at] = *vf;
	m->count++;
	return RR_PB_PERR_OK;
}

/* Bind the type of a field (message or enum) that the union has or does not have yet. */
static rr_pb_perr_t bind_type(rr_pbu_t *w, rr_pbu_pass_t *p, uint8_t kind, uint32_t ti,
                              uint32_t cand, rr_pb_str_t site, uint16_t number, uint32_t *out)
{
	*out = RR_PBU_NONE;

	if (kind == RR_PB_K_MESSAGE) {
		return rr_pbu_bind_msg(w, p, ti, cand, site, number, out);
	}

	if (kind == RR_PB_K_ENUM) {
		return rr_pbu_bind_enum(w, p, ti, cand, site, number, out);
	}

	return RR_PB_PERR_OK;
}

static rr_pb_perr_t check_groups(rr_pbu_t *w, rr_pbu_pass_t *p, const rr_pb_cmsg_t *n,
                                 const rr_pb_cfield_t *nf, const rr_pb_vfield_t *uf, groups_t *g)
{
	uint8_t ng = nf->oneof;
	uint8_t ug = uf->oneof;

	if (ng >= RR_PB_MAX_ONEOFS || ug >= RR_PB_MAX_ONEOFS) {
		rr_pbu_viol(w, p, RR_PB_VIOL_LIMIT, n->name, nf->number, false, 0, 0);
		return RR_PB_PERR_OK;
	}

	bool bad = false;

	if (g->n2u[ng] == NO_GROUP) {
		g->n2u[ng] = ug;
	} else if (g->n2u[ng] != ug) {
		bad = true;
	}

	if (g->u2n[ug] == NO_GROUP) {
		g->u2n[ug] = ng;
	} else if (g->u2n[ug] != ng) {
		bad = true;
	}

	if (bad) {
		rr_pbu_viol(w, p, RR_PB_VIOL_ONEOF, n->name, nf->number, false, 0, 0);
	}

	return RR_PB_PERR_OK;
}

static rr_pb_perr_t check_map(rr_pbu_t *w, rr_pbu_pass_t *p, const rr_pb_cmsg_t *n,
                              const rr_pb_cfield_t *nf, uint32_t ui)
{
	uint32_t entry = find(&w->msgs[ui], nf->number)->index;
	const rr_pb_vfield_t *k = &w->msgs[entry].fields[0];
	const rr_pb_vfield_t *v = &w->msgs[entry].fields[1];
	uint32_t cand = v->index;

	if (k->kind != nf->key_kind) {
		rr_pbu_viol(w, p, RR_PB_VIOL_FIELD_TYPE, n->name, nf->number, false, k->kind, nf->key_kind);
		return RR_PB_PERR_OK;
	}

	if (v->kind != nf->value_kind) {
		rr_pbu_viol(w, p, RR_PB_VIOL_FIELD_TYPE, n->name, nf->number, false, v->kind,
		            nf->value_kind);
		return RR_PB_PERR_OK;
	}

	uint32_t bound;

	RR_PBU_TRY(bind_type(w, p, nf->value_kind, nf->index, cand, n->name, nf->number, &bound));

	if (bound == RR_PBU_NONE &&
	    (nf->value_kind == RR_PB_K_MESSAGE || nf->value_kind == RR_PB_K_ENUM)) {
		return RR_PB_PERR_OK;
	}

	w->msgs[entry].fields[0].mask = (uint16_t) (w->msgs[entry].fields[0].mask | p->bit);
	w->msgs[entry].fields[1].mask = (uint16_t) (w->msgs[entry].fields[1].mask | p->bit);
	return RR_PB_PERR_OK;
}

/* A field number that the union has: the new schema must agree with it, and the mask gains the bit.
 */
static rr_pb_perr_t check_field(rr_pbu_t *w, rr_pbu_pass_t *p, const rr_pb_cmsg_t *n, uint32_t ui,
                                const rr_pb_cfield_t *nf, groups_t *g)
{
	rr_pb_vfield_t *uf = find(&w->msgs[ui], nf->number);
	uint8_t old_kind = norm_kind(uf);
	uint8_t flags = uf->flags;
	uint32_t cand = uf->index;

	if (old_kind != nf->kind) {
		rr_pbu_viol(w, p, RR_PB_VIOL_FIELD_TYPE, n->name, nf->number, false, old_kind, nf->kind);
		return RR_PB_PERR_OK;
	}

	if (nf->kind == RR_PB_K_MAP) {
		RR_PBU_TRY(check_map(w, p, n, nf, ui));
		uf = find(&w->msgs[ui], nf->number);
		uf->mask = (uint16_t) (uf->mask | p->bit);
		return RR_PB_PERR_OK;
	}

	if (((flags ^ nf->flags) & RR_PB_FIELD_REPEATED) != 0) {
		rr_pbu_viol(w, p, RR_PB_VIOL_CARDINALITY, n->name, nf->number, false, old_kind, nf->kind);
		return RR_PB_PERR_OK;
	}

	if (((flags ^ nf->flags) & RR_PB_FIELD_ONEOF) != 0) {
		rr_pbu_viol(w, p, RR_PB_VIOL_ONEOF, n->name, nf->number, false, 0, 0);
		return RR_PB_PERR_OK;
	}

	if ((flags & RR_PB_FIELD_ONEOF) != 0) {
		RR_PBU_TRY(check_groups(w, p, n, nf, uf, g));
	}

	uint32_t bound;

	RR_PBU_TRY(bind_type(w, p, nf->kind, nf->index, cand, n->name, nf->number, &bound));

	if (bound == RR_PBU_NONE && (nf->kind == RR_PB_K_MESSAGE || nf->kind == RR_PB_K_ENUM)) {
		return RR_PB_PERR_OK;
	}

	uf = find(&w->msgs[ui], nf->number);
	uf->mask = (uint16_t) (uf->mask | p->bit);
	return RR_PB_PERR_OK;
}

static rr_pb_perr_t make_entry(rr_pbu_t *w, rr_pbu_pass_t *p, const rr_pb_cmsg_t *n,
                               const rr_pb_cfield_t *nf, uint32_t *entry)
{
	uint32_t e;
	uint32_t bound;

	*entry = RR_PBU_NONE;
	RR_PBU_TRY(rr_pbu_new_msg(w, &e));

	rr_pb_vfield_t kv[2];

	memset(kv, 0, sizeof(kv));
	kv[0].number = 1;
	kv[0].kind = nf->key_kind;
	kv[0].mask = p->bit;
	kv[0].oneof = RR_PB_NO_ONEOF;
	kv[1].number = 2;
	kv[1].kind = nf->value_kind;
	kv[1].mask = p->bit;
	kv[1].oneof = RR_PB_NO_ONEOF;

	RR_PBU_TRY(insert(w, e, &kv[0]));
	RR_PBU_TRY(insert(w, e, &kv[1]));
	RR_PBU_TRY(
	    bind_type(w, p, nf->value_kind, nf->index, RR_PBU_NONE, n->name, nf->number, &bound));

	if (bound == RR_PBU_NONE &&
	    (nf->value_kind == RR_PB_K_MESSAGE || nf->value_kind == RR_PB_K_ENUM)) {
		return RR_PB_PERR_OK;
	}

	if (bound != RR_PBU_NONE) {
		w->msgs[e].fields[1].index = (uint16_t) bound;
	}

	*entry = e;
	return RR_PB_PERR_OK;
}

/* A field number that the union does not have: add it with the bit of this schema. */
static rr_pb_perr_t add_field(rr_pbu_t *w, rr_pbu_pass_t *p, const rr_pb_cmsg_t *n, uint32_t ui,
                              const rr_pb_cfield_t *nf, groups_t *g)
{
	rr_pb_vfield_t vf;
	uint32_t bound = RR_PBU_NONE;

	memset(&vf, 0, sizeof(vf));
	vf.number = nf->number;
	vf.kind = nf->kind;
	vf.flags = nf->flags;
	vf.mask = p->bit;
	vf.oneof = RR_PB_NO_ONEOF;

	if (nf->kind == RR_PB_K_MAP) {
		RR_PBU_TRY(make_entry(w, p, n, nf, &bound));

		if (bound == RR_PBU_NONE) {
			return RR_PB_PERR_OK;
		}

		vf.kind = RR_PB_K_MESSAGE;
		vf.flags = (uint8_t) (nf->flags | RR_PB_FIELD_REPEATED | RR_PB_FIELD_MAP);
		vf.index = (uint16_t) bound;
	} else if (nf->kind == RR_PB_K_MESSAGE || nf->kind == RR_PB_K_ENUM) {
		RR_PBU_TRY(bind_type(w, p, nf->kind, nf->index, RR_PBU_NONE, n->name, nf->number, &bound));

		if (bound == RR_PBU_NONE) {
			return RR_PB_PERR_OK;
		}

		vf.index = (uint16_t) bound;
	}

	if ((nf->flags & RR_PB_FIELD_ONEOF) != 0) {
		uint8_t ng = nf->oneof;

		if (ng >= RR_PB_MAX_ONEOFS) {
			rr_pbu_viol(w, p, RR_PB_VIOL_LIMIT, n->name, nf->number, false, 0, 0);
			return RR_PB_PERR_OK;
		}

		if (g->n2u[ng] == NO_GROUP) {
			if (w->msgs[ui].groups >= RR_PB_MAX_ONEOFS) {
				rr_pbu_viol(w, p, RR_PB_VIOL_LIMIT, n->name, nf->number, false, 0, 0);
				return RR_PB_PERR_OK;
			}

			g->n2u[ng] = (uint8_t) w->msgs[ui].groups++;
			g->u2n[g->n2u[ng]] = ng;
		}

		vf.oneof = g->n2u[ng];
	}

	rr_pb_perr_t rc = insert(w, ui, &vf);

	if (rc == RR_PB_PERR_LIMIT) {
		rr_pbu_viol(w, p, RR_PB_VIOL_LIMIT, n->name, nf->number, false, 0, 0);
		return RR_PB_PERR_OK;
	}

	return rc;
}

rr_pb_perr_t rr_pbu_add_deferred(rr_pbu_t *w, rr_pbu_pass_t *p, rr_pbu_defer_t d)
{
	const rr_pb_cmsg_t *n = &p->s->msgs[d.msg];

	return add_field(w, p, n, (uint32_t) p->mmap[d.msg] - 1u, &n->fields[d.field],
	                 &p->groups[d.msg]);
}

rr_pb_perr_t rr_pbu_merge_msg(rr_pbu_t *w, rr_pbu_pass_t *p, uint32_t ni, uint32_t ui)
{
	const rr_pb_cmsg_t *n = &p->s->msgs[ni];
	rr_pbu_groups_t *g = &p->groups[ni];
	size_t before = w->bad;

	memset(g, NO_GROUP, sizeof(*g));

	for (uint32_t i = 0; i < n->field_count; i++) {
		const rr_pbu_msg_t *u = &w->msgs[ui];

		if (rr_pbu_in_ranges(u->reserved, u->reserved_count, n->fields[i].number)) {
			rr_pbu_viol(w, p, RR_PB_VIOL_RESERVED, n->name, n->fields[i].number, false, 0, 0);
		}
	}

	for (uint32_t i = 0; i < n->field_count; i++) {
		if (find(&w->msgs[ui], n->fields[i].number) != NULL) {
			RR_PBU_TRY(check_field(w, p, n, ui, &n->fields[i], g));
		} else {
			p->defer[p->dtail].msg = (uint16_t) ni;
			p->defer[p->dtail].field = (uint16_t) i;
			p->dtail++;
		}
	}

	for (uint32_t i = 0; w->bad == before && i < w->msgs[ui].count; i++) {
		const rr_pb_vfield_t *f = &w->msgs[ui].fields[i];

		if ((f->mask & p->bit) == 0 &&
		    !rr_pbu_in_ranges(n->reserved, n->reserved_count, f->number)) {
			rr_pbu_viol(w, p, RR_PB_VIOL_REMOVED, n->name, f->number, false, norm_kind(f), 0);
		}
	}

	rr_pbu_msg_t *u = &w->msgs[ui];

	return rr_pbu_add_ranges(w, &u->reserved, &u->reserved_count, &u->reserved_cap, n->reserved,
	                         n->reserved_count);
}
