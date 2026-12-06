/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PROTOBUF_VTABLE_H
#define RR_PROTOBUF_VTABLE_H

#include "rr_protobuf_compile.h"

/*
 * The validation table: what the validator reads. Every field and enum value carries a mask of the
 * versions that define it. One schema gives one version, bit 0. A map field becomes a repeated
 * message field whose type is a built-in entry message with the key at 1 and the value at 2.
 */

#define RR_PB_FIRST_VERSION_MASK 1u
#define RR_PB_FIELD_MAP 8u /* a repeated entry message that stands for a map field */

typedef struct {
	uint16_t number;
	uint16_t index; /* ENUM or MESSAGE: the type */
	uint16_t mask;
	uint8_t kind; /* 0 to 14 scalar, RR_PB_K_ENUM or RR_PB_K_MESSAGE */
	uint8_t flags;
	uint8_t oneof;
	uint8_t pos; /* the bit of the field in the seen bitmap */
} rr_pb_vfield_t;

typedef struct {
	rr_pb_vfield_t *fields; /* sorted by number */
	uint8_t *direct;        /* number to pos + 1; NULL when max_number is over 255 */
	uint16_t field_count;
	uint16_t max_number;
} rr_pb_vmsg_t;

typedef struct {
	uint16_t *numbers; /* sorted */
	uint16_t *masks;
	uint16_t count;
} rr_pb_venum_t;

typedef struct {
	rr_pb_vmsg_t *msgs;
	rr_pb_venum_t *enums;
	uint16_t msg_count;
	uint16_t enum_count;
	uint16_t root;
	uint16_t live; /* the versions that a validation starts with */
} rr_pb_vtable_t;

/*
 * One schema as one version: a merge of one. Everything is in the alloc allocator and does not
 * point into the schema. scratch holds the working tables: free it all after the call.
 */
rr_pb_perr_t rr_pb_vtable_build(const rr_pb_alloc_t *alloc, const rr_pb_alloc_t *scratch,
                                const rr_pb_schema_t *schema, rr_pb_vtable_t **out);

#endif
