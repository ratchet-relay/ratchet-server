#include <string.h>

#include "rr_protobuf_limits.h"
#include "rr_protobuf_vtable.h"

static void *take(const rr_pb_alloc_t *a, size_t size)
{
	void *p = a->alloc(a->ctx, size);

	if (p != NULL) {
		memset(p, 0, size);
	}

	return p;
}

static rr_pb_perr_t finish(const rr_pb_alloc_t *a, rr_pb_vmsg_t *m, rr_pb_vfield_t *fields,
                           uint16_t count)
{
	m->fields = fields;
	m->field_count = count;
	m->max_number = count != 0 ? fields[count - 1].number : 0;

	if (count == 0 || m->max_number > 255) {
		return RR_PB_PERR_OK;
	}

	uint8_t *d = take(a, (size_t) m->max_number + 1);

	if (d == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	for (uint16_t i = 0; i < count; i++) {
		d[fields[i].number] = (uint8_t) (fields[i].pos + 1);
	}

	m->direct = d;
	return RR_PB_PERR_OK;
}

static rr_pb_perr_t build_entry(const rr_pb_alloc_t *a, const rr_pb_cfield_t *src,
                                rr_pb_vmsg_t *dst)
{
	rr_pb_vfield_t *f = take(a, 2 * sizeof(*f));

	if (f == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	f[0].number = 1;
	f[0].kind = src->key_kind;
	f[0].mask = RR_PB_FIRST_VERSION_MASK;
	f[1].number = 2;
	f[1].kind = src->value_kind;
	f[1].index = src->index;
	f[1].mask = RR_PB_FIRST_VERSION_MASK;
	f[1].pos = 1;
	return finish(a, dst, f, 2);
}

static rr_pb_perr_t build_msg(const rr_pb_alloc_t *a, rr_pb_vtable_t *t, const rr_pb_cmsg_t *src,
                              uint16_t *next, rr_pb_vmsg_t *dst)
{
	rr_pb_vfield_t *f = NULL;

	if (src->field_count > RR_PB_MAX_FIELDS) {
		return RR_PB_PERR_LIMIT;
	}

	if (src->field_count != 0) {
		f = take(a, src->field_count * sizeof(*f));

		if (f == NULL) {
			return RR_PB_PERR_NOMEM;
		}
	}

	for (uint16_t i = 0; i < src->field_count; i++) {
		const rr_pb_cfield_t *c = &src->fields[i];

		f[i].number = c->number;
		f[i].index = c->index;
		f[i].mask = RR_PB_FIRST_VERSION_MASK;
		f[i].kind = c->kind;
		f[i].flags = c->flags;
		f[i].oneof = c->oneof;
		f[i].pos = (uint8_t) i;

		if (c->kind == RR_PB_K_MAP) {
			rr_pb_perr_t rc = build_entry(a, c, &t->msgs[*next]);

			if (rc != RR_PB_PERR_OK) {
				return rc;
			}

			f[i].kind = RR_PB_K_MESSAGE;
			f[i].flags = (uint8_t) (c->flags | RR_PB_FIELD_REPEATED);
			f[i].index = *next;
			(*next)++;
		}
	}

	return finish(a, dst, f, src->field_count);
}

static rr_pb_perr_t build_enums(const rr_pb_alloc_t *a, rr_pb_vtable_t *t, const rr_pb_schema_t *s)
{
	for (uint16_t i = 0; i < s->enum_count; i++) {
		const rr_pb_cenum_t *src = &s->enums[i];
		rr_pb_venum_t *dst = &t->enums[i];

		if (src->count == 0) {
			continue;
		}

		dst->numbers = take(a, src->count * sizeof(uint16_t));
		dst->masks = take(a, src->count * sizeof(uint16_t));

		if (dst->numbers == NULL || dst->masks == NULL) {
			return RR_PB_PERR_NOMEM;
		}

		dst->count = src->count;

		for (uint16_t k = 0; k < src->count; k++) {
			dst->numbers[k] = src->numbers[k];
			dst->masks[k] = RR_PB_FIRST_VERSION_MASK;
		}
	}

	return RR_PB_PERR_OK;
}

rr_pb_perr_t rr_pb_vtable_build(const rr_pb_alloc_t *a, const rr_pb_schema_t *s,
                                rr_pb_vtable_t **out)
{
	*out = NULL;

	if (s->msg_count == 0 || s->root >= s->msg_count) {
		return RR_PB_PERR_SCHEMA;
	}

	size_t total = s->msg_count;

	for (uint16_t i = 0; i < s->msg_count; i++) {
		for (uint16_t k = 0; k < s->msgs[i].field_count; k++) {
			if (s->msgs[i].fields[k].kind == RR_PB_K_MAP) {
				total++;
			}
		}
	}

	if (total > UINT16_MAX) {
		return RR_PB_PERR_LIMIT;
	}

	rr_pb_vtable_t *t = take(a, sizeof(*t));

	if (t == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	t->msgs = take(a, total * sizeof(rr_pb_vmsg_t));

	if (s->enum_count != 0) {
		t->enums = take(a, s->enum_count * sizeof(rr_pb_venum_t));
	}

	if (t->msgs == NULL || (s->enum_count != 0 && t->enums == NULL)) {
		return RR_PB_PERR_NOMEM;
	}

	t->msg_count = (uint16_t) total;
	t->enum_count = s->enum_count;
	t->root = s->root;
	t->live = RR_PB_FIRST_VERSION_MASK;

	rr_pb_perr_t rc = build_enums(a, t, s);
	uint16_t next = s->msg_count;

	for (uint16_t i = 0; rc == RR_PB_PERR_OK && i < s->msg_count; i++) {
		rc = build_msg(a, t, &s->msgs[i], &next, &t->msgs[i]);
	}

	if (rc != RR_PB_PERR_OK) {
		return rc;
	}

	*out = t;
	return RR_PB_PERR_OK;
}
