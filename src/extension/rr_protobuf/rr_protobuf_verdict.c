#include <stdint.h>

#include "rr_protobuf_verdict.h"

typedef struct {
	char *out;
	size_t cap;
	size_t len;
} text_t;

static void put_str(text_t *t, const char *s)
{
	for (; *s != '\0' && t->len + 1u < t->cap; s++) {
		t->out[t->len++] = *s;
	}

	t->out[t->len] = '\0';
}

static void put_num(text_t *t, uint64_t n)
{
	char digits[20];
	size_t count = 0;

	do {
		digits[count++] = (char) ('0' + n % 10u);
		n /= 10u;
	} while (n != 0);

	while (count > 0 && t->len + 1u < t->cap) {
		t->out[t->len++] = digits[--count];
	}

	t->out[t->len] = '\0';
}

static const char *reason_of(rr_pb_vcode_t code)
{
	switch (code) {
		case RR_PB_V_MALFORMED:
			return "malformed bytes";
		case RR_PB_V_UNKNOWN_FIELD:
			return "unknown field";
		case RR_PB_V_WIRE_TYPE:
			return "wrong wire type for field";
		case RR_PB_V_UNKNOWN_ENUM:
			return "unknown enum number in field";
		case RR_PB_V_UTF8:
			return "invalid UTF-8 in field";
		case RR_PB_V_RANGE:
			return "value out of range in field";
		case RR_PB_V_REPEATED_SINGULAR:
			return "repeated singular field";
		case RR_PB_V_ONEOF:
			return "second member of a oneof, field";
		case RR_PB_V_DEPTH:
			return "nesting too deep at field";
		case RR_PB_V_NO_VERSION:
			return "no accepted version fits the message";
		default:
			return "rejected";
	}
}

size_t rr_pb_verdict_text(const rr_pb_verdict_t *v, char *out, size_t cap)
{
	text_t t = {out, cap, 0};

	if (cap == 0) {
		return 0;
	}

	out[0] = '\0';
	put_str(&t, reason_of(v->code));

	if (v->field != 0) {
		put_str(&t, " ");
		put_num(&t, v->field);
	}

	if (v->depth > 0) {
		put_str(&t, " at path ");

		for (size_t i = 0; i < v->depth && i < RR_PB_MAX_NEST; i++) {
			put_str(&t, i == 0 ? "" : ".");
			put_num(&t, v->path[i]);
		}
	}

	put_str(&t, ", offset ");
	put_num(&t, v->offset);
	return t.len;
}
