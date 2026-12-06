/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "rr_protobuf_compile_internal.h"

typedef struct {
	int32_t *cidx; /* per symbol: the compiled index, or -1 */
	uint32_t msg_syms[RR_PB_MAX_MESSAGES];
	uint32_t enum_syms[RR_PB_MAX_ENUMS];
	uint32_t msg_n;
	uint32_t enum_n;
} reach_t;

static rr_pb_perr_t add_type(rr_pbc_t *c, reach_t *r, uint32_t sym, const rr_pb_field_t *at)
{
	const rr_pbc_sym_t *s = &c->syms[sym];

	if (r->cidx[sym] >= 0) {
		return RR_PB_PERR_OK;
	}

	if (s->msg != NULL) {
		if (r->msg_n >= RR_PB_MAX_MESSAGES) {
			return rr_pbc_fail(c, RR_PB_PERR_LIMIT, s->file, at->line, at->col,
			                   "the schema has more than 256 message types", at->name);
		}

		r->cidx[sym] = (int32_t) r->msg_n;
		r->msg_syms[r->msg_n++] = sym;
		return RR_PB_PERR_OK;
	}

	if (r->enum_n >= RR_PB_MAX_ENUMS) {
		return rr_pbc_fail(c, RR_PB_PERR_LIMIT, s->file, at->line, at->col,
		                   "the schema has more than 128 enum types", at->name);
	}

	r->cidx[sym] = (int32_t) r->enum_n;
	r->enum_syms[r->enum_n++] = sym;
	return RR_PB_PERR_OK;
}

static rr_pb_perr_t collect_reachable(rr_pbc_t *c, reach_t *r, int32_t root)
{
	r->msg_syms[r->msg_n++] = (uint32_t) root;
	r->cidx[root] = 0;

	for (uint32_t q = 0; q < r->msg_n; q++) {
		const rr_pbc_sym_t *s = &c->syms[r->msg_syms[q]];
		uint32_t idx = 0;

		for (const rr_pb_field_t *f = s->msg->fields; f != NULL; f = f->next) {
			if (s->res[idx] >= 0) {
				RR_PBC_TRY(add_type(c, r, (uint32_t) s->res[idx], f));
			}

			idx++;
		}
	}

	return RR_PB_PERR_OK;
}

static rr_pb_perr_t copy_name(rr_pbc_t *c, rr_pb_str_t src, rr_pb_str_t *dst)
{
	char *p = rr_pbc_new(c, c->out, src.len, 1);

	if (p == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	memcpy(p, src.text, src.len);
	dst->text = p;
	dst->len = src.len;
	return RR_PB_PERR_OK;
}

static uint8_t scalar_kind(rr_pb_type_t t)
{
	return (uint8_t) t;
}

static void fill_field(const reach_t *r, const rr_pbc_sym_t *s, uint32_t idx,
                       const rr_pb_field_t *f, const rr_pbc_t *c, rr_pb_cfield_t *out)
{
	out->number = (uint16_t) f->number;
	out->oneof = f->oneof >= 0 ? (uint8_t) f->oneof : RR_PB_NO_ONEOF;
	out->flags = (uint8_t) ((f->label == RR_PB_LABEL_REPEATED ? RR_PB_FIELD_REPEATED : 0) |
	                        (f->label == RR_PB_LABEL_OPTIONAL ? RR_PB_FIELD_OPTIONAL : 0) |
	                        (f->oneof >= 0 ? RR_PB_FIELD_ONEOF : 0));

	rr_pb_type_t scalar_or_named = f->type == RR_PB_T_MAP ? f->value_type : f->type;
	uint8_t kind = scalar_kind(scalar_or_named);
	uint16_t index = 0;

	if (scalar_or_named == RR_PB_T_NAMED) {
		uint32_t target = (uint32_t) s->res[idx];

		kind = c->syms[target].msg != NULL ? (uint8_t) RR_PB_K_MESSAGE : (uint8_t) RR_PB_K_ENUM;
		index = (uint16_t) r->cidx[target];
	}

	if (f->type == RR_PB_T_MAP) {
		out->kind = (uint8_t) RR_PB_K_MAP;
		out->key_kind = scalar_kind(f->key_type);
		out->value_kind = kind;
	} else {
		out->kind = kind;
	}

	out->index = index;
}

static rr_pb_perr_t copy_reserved(rr_pbc_t *c, const rr_pb_reserved_t *src, rr_pb_crange_t **dst,
                                  uint16_t *count)
{
	size_t n = 0;

	for (const rr_pb_range_t *g = src->ranges; g != NULL; g = g->next) {
		n++;
	}

	if (n == 0) {
		return RR_PB_PERR_OK;
	}

	if (n > UINT16_MAX) {
		return RR_PB_PERR_LIMIT;
	}

	rr_pb_crange_t *out = rr_pbc_new(c, c->out, n, sizeof(*out));

	if (out == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	size_t i = 0;

	for (const rr_pb_range_t *g = src->ranges; g != NULL; g = g->next) {
		out[i].lo = (uint16_t) g->lo;
		out[i].hi = (uint16_t) g->hi;
		i++;
	}

	*dst = out;
	*count = (uint16_t) n;
	return RR_PB_PERR_OK;
}

static rr_pb_perr_t build_msg(rr_pbc_t *c, const reach_t *r, uint32_t cmsg_idx, rr_pb_schema_t *out)
{
	const rr_pbc_sym_t *s = &c->syms[r->msg_syms[cmsg_idx]];
	rr_pb_cmsg_t *m = &out->msgs[cmsg_idx];

	RR_PBC_TRY(copy_name(c, s->qname, &m->name));
	RR_PBC_TRY(copy_reserved(c, &s->msg->reserved, &m->reserved, &m->reserved_count));
	m->field_count = (uint16_t) s->msg->field_count;
	m->oneof_count = (uint16_t) s->msg->oneof_count;
	m->fields = rr_pbc_new(c, c->out, s->msg->field_count, sizeof(*m->fields));

	if (m->fields == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	uint32_t idx = 0;

	for (const rr_pb_field_t *f = s->msg->fields; f != NULL; f = f->next) {
		rr_pb_cfield_t cf;
		uint32_t at = idx;

		memset(&cf, 0, sizeof(cf));
		RR_PBC_TRY(copy_name(c, f->name, &cf.name));
		fill_field(r, s, idx, f, c, &cf);

		while (at > 0 && m->fields[at - 1].number > cf.number) {
			m->fields[at] = m->fields[at - 1];
			at--;
		}

		m->fields[at] = cf;
		idx++;

		if (cf.number > m->max_number) {
			m->max_number = cf.number;
		}
	}

	return RR_PB_PERR_OK;
}

static rr_pb_perr_t build_enum(rr_pbc_t *c, const reach_t *r, uint32_t cenum_idx,
                               rr_pb_schema_t *out)
{
	const rr_pbc_sym_t *s = &c->syms[r->enum_syms[cenum_idx]];
	rr_pb_cenum_t *e = &out->enums[cenum_idx];

	RR_PBC_TRY(copy_name(c, s->qname, &e->name));
	RR_PBC_TRY(copy_reserved(c, &s->enm->reserved, &e->reserved, &e->reserved_count));
	e->count = (uint16_t) s->enm->value_count;
	e->numbers = rr_pbc_new(c, c->out, s->enm->value_count, sizeof(*e->numbers));

	if (e->numbers == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	uint32_t n = 0;

	for (const rr_pb_enum_value_t *v = s->enm->values; v != NULL; v = v->next) {
		uint32_t at = n;

		while (at > 0 && e->numbers[at - 1] > v->number) {
			e->numbers[at] = e->numbers[at - 1];
			at--;
		}

		e->numbers[at] = (uint16_t) v->number;
		n++;
	}

	return RR_PB_PERR_OK;
}

typedef struct {
	const rr_pb_schema_t *s;
	int idx[RR_PB_MAX_MESSAGES];
	int low[RR_PB_MAX_MESSAGES];
	int comp[RR_PB_MAX_MESSAGES];
	int stack[RR_PB_MAX_MESSAGES];
	bool on[RR_PB_MAX_MESSAGES];
	int sp;
	int counter;
	int ncomp;
} scc_t;

static int edge_target(const rr_pb_cfield_t *f)
{
	if (f->kind == RR_PB_K_MESSAGE ||
	    (f->kind == RR_PB_K_MAP && f->value_kind == RR_PB_K_MESSAGE)) {
		return (int) f->index;
	}

	return -1;
}

static void strong(scc_t *t, int v)
{
	const rr_pb_cmsg_t *m = &t->s->msgs[v];

	t->counter++;
	t->idx[v] = t->counter;
	t->low[v] = t->counter;
	t->stack[t->sp++] = v;
	t->on[v] = true;

	for (uint32_t i = 0; i < m->field_count; i++) {
		int w = edge_target(&m->fields[i]);

		if (w < 0) {
			continue;
		}

		if (t->idx[w] == 0) {
			strong(t, w);

			if (t->low[w] < t->low[v]) {
				t->low[v] = t->low[w];
			}
		} else if (t->on[w] && t->idx[w] < t->low[v]) {
			t->low[v] = t->idx[w];
		}
	}

	if (t->low[v] == t->idx[v]) {
		int w;

		do {
			w = t->stack[--t->sp];
			t->on[w] = false;
			t->comp[w] = t->ncomp;
		} while (w != v);

		t->ncomp++;
	}
}

/* The longest chain of message levels from the root. A group that refers to itself is one level. */
static uint32_t schema_depth(const rr_pb_schema_t *s)
{
	scc_t t;
	uint32_t depth[RR_PB_MAX_MESSAGES];

	memset(&t, 0, sizeof(t));
	memset(depth, 0, sizeof(depth));
	t.s = s;
	strong(&t, (int) s->root);

	for (int id = 0; id < t.ncomp; id++) {
		uint32_t best = 0;

		for (uint32_t v = 0; v < s->msg_count; v++) {
			if (t.comp[v] != id) {
				continue;
			}

			for (uint32_t i = 0; i < s->msgs[v].field_count; i++) {
				int w = edge_target(&s->msgs[v].fields[i]);

				if (w >= 0 && t.comp[w] != id && depth[t.comp[w]] > best) {
					best = depth[t.comp[w]];
				}
			}
		}

		depth[id] = best + 1;
	}

	return depth[t.comp[s->root]];
}

rr_pb_perr_t rr_pbc_build(rr_pbc_t *c, int32_t root, rr_pb_schema_t **schema)
{
	reach_t *r = rr_pbc_new(c, c->scratch, 1, sizeof(*r));

	if (r == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	r->cidx = rr_pbc_new(c, c->scratch, c->sym_count, sizeof(*r->cidx));

	if (r->cidx == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	for (uint32_t i = 0; i < c->sym_count; i++) {
		r->cidx[i] = -1;
	}

	RR_PBC_TRY(collect_reachable(c, r, root));

	rr_pb_schema_t *out = rr_pbc_new(c, c->out, 1, sizeof(*out));

	if (out == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	out->msgs = rr_pbc_new(c, c->out, r->msg_n, sizeof(*out->msgs));
	out->enums = rr_pbc_new(c, c->out, r->enum_n, sizeof(*out->enums));

	if (out->msgs == NULL || out->enums == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	out->msg_count = (uint16_t) r->msg_n;
	out->enum_count = (uint16_t) r->enum_n;
	out->root = 0;

	for (uint32_t i = 0; i < r->msg_n; i++) {
		RR_PBC_TRY(build_msg(c, r, i, out));
	}

	for (uint32_t i = 0; i < r->enum_n; i++) {
		RR_PBC_TRY(build_enum(c, r, i, out));
	}

	uint32_t depth = schema_depth(out);

	if (depth > RR_PB_MAX_NEST) {
		const rr_pb_msg_t *m = c->syms[root].msg;

		return rr_pbc_fail(c, RR_PB_PERR_SCHEMA, c->syms[root].file, m->line, m->col,
		                   "the messages are nested more than 16 levels deep", m->name);
	}

	out->depth = (uint8_t) depth;
	*schema = out;
	return RR_PB_PERR_OK;
}
