/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "rr_protobuf_compile_internal.h"

static bool name_eq(rr_pb_str_t a, rr_pb_str_t b)
{
	return a.len == b.len && memcmp(a.text, b.text, a.len) == 0;
}

static bool in_ranges(const rr_pb_reserved_t *r, uint32_t n)
{
	for (const rr_pb_range_t *range = r->ranges; range != NULL; range = range->next) {
		if (n >= range->lo && n <= range->hi) {
			return true;
		}
	}

	return false;
}

static bool in_names(const rr_pb_reserved_t *r, rr_pb_str_t name)
{
	for (const rr_pb_name_t *n = r->names; n != NULL; n = n->next) {
		if (name_eq(n->name, name)) {
			return true;
		}
	}

	return false;
}

static rr_pb_perr_t check_msg(rr_pbc_t *c, const rr_pbc_sym_t *s)
{
	const rr_pb_msg_t *m = s->msg;

	for (const rr_pb_field_t *f = m->fields; f != NULL; f = f->next) {
		for (const rr_pb_field_t *g = m->fields; g != f; g = g->next) {
			if (name_eq(f->name, g->name)) {
				return rr_pbc_fail(c, RR_PB_PERR_DUPLICATE, s->file, f->line, f->col,
				                   "two fields have the same name", f->name);
			}

			if (f->number == g->number) {
				return rr_pbc_fail(c, RR_PB_PERR_DUPLICATE, s->file, f->line, f->col,
				                   "two fields have the same number", f->name);
			}
		}

		if (in_ranges(&m->reserved, f->number)) {
			return rr_pbc_fail(c, RR_PB_PERR_DUPLICATE, s->file, f->line, f->col,
			                   "the field number is reserved", f->name);
		}

		if (in_names(&m->reserved, f->name)) {
			return rr_pbc_fail(c, RR_PB_PERR_DUPLICATE, s->file, f->line, f->col,
			                   "the field name is reserved", f->name);
		}
	}

	return RR_PB_PERR_OK;
}

static rr_pb_perr_t check_enum(rr_pbc_t *c, const rr_pbc_sym_t *s)
{
	const rr_pb_enum_t *e = s->enm;

	if (e->values == NULL) {
		return rr_pbc_fail(c, RR_PB_PERR_SCHEMA, s->file, e->line, e->col,
		                   "an enum needs at least one value", e->name);
	}

	if (e->values->number != 0) {
		return rr_pbc_fail(c, RR_PB_PERR_SCHEMA, s->file, e->values->line, e->values->col,
		                   "the first enum value must be 0", e->values->name);
	}

	for (const rr_pb_enum_value_t *v = e->values; v != NULL; v = v->next) {
		for (const rr_pb_enum_value_t *w = e->values; w != v; w = w->next) {
			if (name_eq(v->name, w->name)) {
				return rr_pbc_fail(c, RR_PB_PERR_DUPLICATE, s->file, v->line, v->col,
				                   "two enum values have the same name", v->name);
			}

			if (v->number == w->number) {
				return rr_pbc_fail(c, RR_PB_PERR_DUPLICATE, s->file, v->line, v->col,
				                   "two enum values have the same number", v->name);
			}
		}

		if (in_ranges(&e->reserved, v->number)) {
			return rr_pbc_fail(c, RR_PB_PERR_DUPLICATE, s->file, v->line, v->col,
			                   "the enum number is reserved", v->name);
		}

		if (in_names(&e->reserved, v->name)) {
			return rr_pbc_fail(c, RR_PB_PERR_DUPLICATE, s->file, v->line, v->col,
			                   "the enum name is reserved", v->name);
		}
	}

	return RR_PB_PERR_OK;
}

rr_pb_perr_t rr_pbc_check(rr_pbc_t *c)
{
	for (uint32_t i = 0; i < c->sym_count; i++) {
		const rr_pbc_sym_t *s = &c->syms[i];

		if (s->file >= c->bundle_count) {
			continue;
		}

		RR_PBC_TRY(s->msg != NULL ? check_msg(c, s) : check_enum(c, s));
	}

	return RR_PB_PERR_OK;
}
