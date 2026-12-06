/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>

#include "rr_protobuf_utf8.h"
#include "rr_protobuf_validate.h"

typedef struct {
	uint64_t seen[2]; /* one bit per field position; 128 fields at most */
	size_t end;
	uint32_t msg;
	uint16_t oneof_set;
	uint16_t via; /* the field number that opened the frame */
} frame_t;

typedef struct {
	const rr_pb_vtable_t *t;
	const uint8_t *buf;
	size_t pos;
	size_t sp; /* the index of the current frame */
	uint32_t field;
	uint16_t live;
	frame_t frames[RR_PB_MAX_NEST];
} state_t;

/* The wire type of a field kind: 0 varint, 1 fixed64, 2 length, 5 fixed32. */
static const uint8_t wire_of[17] = {1, 5, 0, 0, 0, 0, 0, 0, 5, 1, 5, 1, 0, 2, 2, 0, 2};

static bool read_varint(const uint8_t *buf, size_t *pos, size_t end, uint64_t *out)
{
	size_t p = *pos;

	if (p < end && buf[p] < 0x80) {
		*out = buf[p];
		*pos = p + 1;
		return true;
	}

	uint64_t v = 0;

	for (unsigned i = 0; i < 10; i++) {
		if (p >= end) {
			return false;
		}

		uint8_t b = buf[p++];

		if (i == 9 && b > 1) {
			return false;
		}

		v |= (uint64_t) (b & 0x7Fu) << (7 * i);

		if (b < 0x80) {
			*out = v;
			*pos = p;
			return true;
		}
	}

	return false;
}

static const rr_pb_vfield_t *find(const rr_pb_vmsg_t *m, uint32_t num, unsigned *pos)
{
	if (m->direct != NULL) {
		if (num > m->max_number || m->direct[num] == 0) {
			return NULL;
		}

		*pos = (unsigned) m->direct[num] - 1;
		return &m->fields[*pos];
	}

	size_t lo = 0;
	size_t hi = m->field_count;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		uint32_t n = m->fields[mid].number;

		if (n == num) {
			*pos = (unsigned) mid;
			return &m->fields[mid];
		}

		if (n < num) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}

	return NULL;
}

static rr_pb_vcode_t enum_value(state_t *s, const rr_pb_vfield_t *fld, uint64_t v)
{
	const rr_pb_venum_t *e = &s->t->enums[fld->index];
	size_t lo = 0;
	size_t hi = e->count;

	if (v > RR_PB_MAX_ENUM_NUMBER) {
		return RR_PB_V_UNKNOWN_ENUM;
	}

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;

		if (e->numbers[mid] == v) {
			s->live &= e->masks[mid];
			return s->live == 0 ? RR_PB_V_NO_VERSION : RR_PB_V_OK;
		}

		if (e->numbers[mid] < v) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}

	return RR_PB_V_UNKNOWN_ENUM;
}

static rr_pb_vcode_t check_scalar(state_t *s, const rr_pb_vfield_t *fld, uint64_t v)
{
	switch (fld->kind) {
		case RR_PB_T_INT32:
			if (v > UINT64_C(0x7FFFFFFF) && v < UINT64_C(0xFFFFFFFF80000000)) {
				return RR_PB_V_RANGE;
			}

			return RR_PB_V_OK;

		case RR_PB_T_UINT32:
		case RR_PB_T_SINT32:
			return v > UINT64_C(0xFFFFFFFF) ? RR_PB_V_RANGE : RR_PB_V_OK;

		case RR_PB_T_BOOL:
			return v > 1 ? RR_PB_V_RANGE : RR_PB_V_OK;

		case RR_PB_K_ENUM:
			return enum_value(s, fld, v);

		default:
			return RR_PB_V_OK;
	}
}

static rr_pb_vcode_t varint_element(state_t *s, const rr_pb_vfield_t *fld, size_t end)
{
	uint64_t v;

	if (!read_varint(s->buf, &s->pos, end, &v)) {
		return RR_PB_V_MALFORMED;
	}

	return check_scalar(s, fld, v);
}

static rr_pb_vcode_t skip_fixed(state_t *s, size_t end, size_t size)
{
	if (end - s->pos < size) {
		return RR_PB_V_MALFORMED;
	}

	s->pos += size;
	return RR_PB_V_OK;
}

static rr_pb_vcode_t push(state_t *s, const rr_pb_vfield_t *fld, size_t n)
{
	if (s->sp + 1 >= RR_PB_MAX_NEST) {
		return RR_PB_V_DEPTH;
	}

	frame_t *f = &s->frames[++s->sp];

	f->seen[0] = 0;
	f->seen[1] = 0;
	f->end = s->pos + n;
	f->msg = fld->index;
	f->oneof_set = 0;
	f->via = fld->number;
	return RR_PB_V_OK;
}

static rr_pb_vcode_t len_element(state_t *s, const rr_pb_vfield_t *fld, size_t end)
{
	uint64_t len;

	if (!read_varint(s->buf, &s->pos, end, &len) || len > end - s->pos) {
		return RR_PB_V_MALFORMED;
	}

	size_t n = (size_t) len;

	if (fld->kind == RR_PB_K_MESSAGE) {
		return push(s, fld, n);
	}

	if (fld->kind == RR_PB_T_STRING && !rr_pb_utf8_valid(s->buf + s->pos, n)) {
		return RR_PB_V_UTF8;
	}

	s->pos += n;
	return RR_PB_V_OK;
}

static rr_pb_vcode_t element(state_t *s, const rr_pb_vfield_t *fld, size_t end)
{
	switch (wire_of[fld->kind]) {
		case 0:
			return varint_element(s, fld, end);

		case 1:
			return skip_fixed(s, end, 8);

		case 5:
			return skip_fixed(s, end, 4);

		default:
			return len_element(s, fld, end);
	}
}

static rr_pb_vcode_t packed(state_t *s, const rr_pb_vfield_t *fld, size_t end)
{
	uint64_t len;

	if (!read_varint(s->buf, &s->pos, end, &len) || len > end - s->pos) {
		return RR_PB_V_MALFORMED;
	}

	size_t stop = s->pos + (size_t) len;
	unsigned wire = wire_of[fld->kind];

	if (wire != 0) {
		size_t size = wire == 1 ? 8 : 4;

		if ((len % size) != 0) {
			return RR_PB_V_MALFORMED;
		}

		s->pos = stop;
		return RR_PB_V_OK;
	}

	while (s->pos < stop) {
		rr_pb_vcode_t rc = varint_element(s, fld, stop);

		if (rc != RR_PB_V_OK) {
			return rc;
		}
	}

	return RR_PB_V_OK;
}

static rr_pb_vcode_t field_value(state_t *s, const rr_pb_vfield_t *fld, unsigned wt, size_t end)
{
	if (wt == wire_of[fld->kind]) {
		return element(s, fld, end);
	}

	if (wt == 2 && (fld->flags & RR_PB_FIELD_REPEATED) != 0) {
		return packed(s, fld, end);
	}

	return RR_PB_V_WIRE_TYPE;
}

static rr_pb_vcode_t presence(frame_t *f, const rr_pb_vfield_t *fld, unsigned pos)
{
	if ((fld->flags & RR_PB_FIELD_REPEATED) == 0) {
		uint64_t bit = UINT64_C(1) << (pos & 63u);
		uint64_t *w = &f->seen[pos >> 6];

		if ((*w & bit) != 0) {
			return RR_PB_V_REPEATED_SINGULAR;
		}

		*w |= bit;
	}

	if ((fld->flags & RR_PB_FIELD_ONEOF) != 0) {
		uint16_t bit = (uint16_t) (1u << fld->oneof);

		if ((f->oneof_set & bit) != 0) {
			return RR_PB_V_ONEOF;
		}

		f->oneof_set = (uint16_t) (f->oneof_set | bit);
	}

	return RR_PB_V_OK;
}

static rr_pb_vcode_t next_field(state_t *s, frame_t *f)
{
	uint64_t tag;

	s->field = 0;

	if (!read_varint(s->buf, &s->pos, f->end, &tag) || (tag >> 32) != 0 || (tag >> 3) == 0) {
		return RR_PB_V_MALFORMED;
	}

	uint32_t num = (uint32_t) (tag >> 3);
	unsigned wt = (unsigned) (tag & 7u);

	s->field = num;

	if (wt > 5) {
		return RR_PB_V_MALFORMED;
	}

	if (wt == 3 || wt == 4) {
		return RR_PB_V_WIRE_TYPE;
	}

	unsigned pos = 0;
	const rr_pb_vfield_t *fld = find(&s->t->msgs[f->msg], num, &pos);

	if (fld == NULL) {
		return RR_PB_V_UNKNOWN_FIELD;
	}

	s->live &= fld->mask;

	if (s->live == 0) {
		return RR_PB_V_NO_VERSION;
	}

	rr_pb_vcode_t rc = presence(f, fld, pos);

	if (rc != RR_PB_V_OK) {
		return rc;
	}

	return field_value(s, fld, wt, f->end);
}

static rr_pb_vcode_t report(const state_t *s, rr_pb_vcode_t code, rr_pb_verdict_t *v)
{
	v->code = code;
	v->field = s->field;
	v->msg = s->frames[s->sp].msg;
	v->offset = s->pos;
	v->version = 0;
	v->depth = (uint8_t) s->sp;

	for (size_t i = 0; i < s->sp; i++) {
		v->path[i] = s->frames[i + 1].via;
	}

	if (code == RR_PB_V_OK) {
		for (unsigned b = 0; b < 16; b++) {
			if ((s->live & (1u << b)) != 0) {
				v->version = (uint8_t) b;
			}
		}
	}

	return code;
}

rr_pb_vcode_t rr_pb_validate(const rr_pb_vtable_t *t, const uint8_t *buf, size_t len,
                             rr_pb_verdict_t *v)
{
	state_t s;

	s.t = t;
	s.buf = buf;
	s.pos = 0;
	s.sp = 0;
	s.field = 0;
	s.live = t->live;
	s.frames[0].seen[0] = 0;
	s.frames[0].seen[1] = 0;
	s.frames[0].end = len;
	s.frames[0].msg = t->root;
	s.frames[0].oneof_set = 0;
	s.frames[0].via = 0;

	for (;;) {
		frame_t *f = &s.frames[s.sp];

		if (s.pos == f->end) {
			if (s.sp == 0) {
				break;
			}

			s.sp--;
			continue;
		}

		rr_pb_vcode_t rc = next_field(&s, f);

		if (rc != RR_PB_V_OK) {
			return report(&s, rc, v);
		}
	}

	s.field = 0;
	return report(&s, RR_PB_V_OK, v);
}
