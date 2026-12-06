/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdint.h>

#include "rr_protobuf_text.h"
#include "rr_protobuf_verdict.h"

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
	rr_pb_text_t t;

	rr_pb_text_init(&t, out, cap);
	rr_pb_text_str(&t, reason_of(v->code));

	if (v->field != 0) {
		rr_pb_text_str(&t, " ");
		rr_pb_text_num(&t, v->field);
	}

	if (v->depth > 0) {
		rr_pb_text_str(&t, " at path ");

		for (size_t i = 0; i < v->depth && i < RR_PB_MAX_NEST; i++) {
			rr_pb_text_str(&t, i == 0 ? "" : ".");
			rr_pb_text_num(&t, v->path[i]);
		}
	}

	rr_pb_text_str(&t, ", offset ");
	rr_pb_text_num(&t, v->offset);
	return t.len;
}
