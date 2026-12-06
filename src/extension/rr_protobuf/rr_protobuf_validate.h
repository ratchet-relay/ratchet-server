/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PROTOBUF_VALIDATE_H
#define RR_PROTOBUF_VALIDATE_H

#include <stddef.h>
#include <stdint.h>

#include "rr_protobuf_limits.h"
#include "rr_protobuf_vtable.h"

/*
 * The validator: one pass over the bytes of one message, an explicit stack of RR_PB_MAX_NEST
 * frames, no allocation. It stops at the first violation. One caller thread per call; the table is
 * read only.
 */

typedef enum {
	RR_PB_V_OK = 0,
	RR_PB_V_MALFORMED, /* a truncated or bad varint, tag, length or wire type */
	RR_PB_V_UNKNOWN_FIELD,
	RR_PB_V_WIRE_TYPE, /* also a group */
	RR_PB_V_UNKNOWN_ENUM,
	RR_PB_V_UTF8,
	RR_PB_V_RANGE,
	RR_PB_V_REPEATED_SINGULAR,
	RR_PB_V_ONEOF,
	RR_PB_V_DEPTH,
	RR_PB_V_NO_VERSION
} rr_pb_vcode_t;

typedef struct {
	rr_pb_vcode_t code;
	uint32_t field;                /* the field number that the code is about; 0 when none */
	uint32_t msg;                  /* the message type that holds the field */
	size_t offset;                 /* the position in the buffer where the check failed */
	uint8_t version;               /* OK: the index of the highest version bit that is left */
	uint8_t depth;                 /* the entries of path */
	uint16_t path[RR_PB_MAX_NEST]; /* the field numbers that opened the levels under the root */
} rr_pb_verdict_t;

/* Validate buf as a message of the root type. v is always filled. Returns v->code. */
rr_pb_vcode_t rr_pb_validate(const rr_pb_vtable_t *t, const uint8_t *buf, size_t len,
                             rr_pb_verdict_t *v);

#endif
