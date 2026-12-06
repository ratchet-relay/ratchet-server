/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PROTOBUF_COMPILE_H
#define RR_PROTOBUF_COMPILE_H

#include <stddef.h>
#include <stdint.h>

#include "rr_protobuf_parse.h"

/*
 * The compile step: a bundle of proto3 files in, the tables of the root message and the types it
 * reaches out. It reads nothing outside the bundle and the built-in well-known files. One owner
 * thread.
 */

typedef struct {
	rr_pb_str_t path;
	rr_pb_str_t text;
} rr_pb_source_t;

typedef struct {
	const rr_pb_source_t *files;
	size_t count;
	size_t root_file;
	rr_pb_str_t root_message; /* the full name, as in shop.v1.Order */
} rr_pb_bundle_t;

/* The kind of a compiled field. 0 to 14 are the scalar types of rr_pb_type_t. */
typedef enum { RR_PB_K_ENUM = 15, RR_PB_K_MESSAGE = 16, RR_PB_K_MAP = 17 } rr_pb_kind_t;

#define RR_PB_FIELD_REPEATED 1u
#define RR_PB_FIELD_OPTIONAL 2u
#define RR_PB_FIELD_ONEOF 4u
#define RR_PB_NO_ONEOF 255u

typedef struct {
	rr_pb_str_t name;
	uint16_t number;
	uint8_t kind;
	uint8_t flags;
	uint8_t oneof;      /* the index of the group, or RR_PB_NO_ONEOF */
	uint8_t key_kind;   /* MAP: the key, a scalar kind */
	uint8_t value_kind; /* MAP: a scalar kind, ENUM or MESSAGE */
	uint16_t index; /* ENUM or MESSAGE: the type; MAP with such a value: the type of the value */
} rr_pb_cfield_t;

typedef struct {
	uint16_t lo;
	uint16_t hi; /* inclusive */
} rr_pb_crange_t;

typedef struct {
	rr_pb_str_t name; /* the full name */
	uint16_t field_count;
	uint16_t oneof_count;
	uint16_t max_number;
	uint16_t reserved_count;
	rr_pb_cfield_t *fields;   /* sorted by number */
	rr_pb_crange_t *reserved; /* the reserved numbers, in source order */
} rr_pb_cmsg_t;

typedef struct {
	rr_pb_str_t name;
	uint16_t count;
	uint16_t reserved_count;
	uint16_t *numbers;        /* sorted, no repeat */
	rr_pb_crange_t *reserved; /* the reserved numbers, in source order */
} rr_pb_cenum_t;

/* Everything in a schema is in the out allocator and does not point into the source. */
typedef struct {
	rr_pb_cmsg_t *msgs; /* msgs[root] is the root message */
	uint16_t msg_count;
	rr_pb_cenum_t *enums;
	uint16_t enum_count;
	uint16_t root;
	uint8_t depth; /* the longest chain of message levels; a recursive group counts as one */
} rr_pb_schema_t;

/*
 * Compile a bundle. scratch holds the parse trees and the work tables: free it all after the
 * call. out holds the schema. A file in the bundle is checked in full,
 * also what the root message does not reach. It returns RR_PB_PERR_OK and sets *schema, or an
 * error, which sets err (the file, the position and the name that the error is about) and *schema
 * to NULL.
 */
rr_pb_perr_t rr_pb_compile(const rr_pb_alloc_t *scratch, const rr_pb_alloc_t *out,
                           const rr_pb_bundle_t *bundle, rr_pb_schema_t **schema,
                           rr_pb_error_t *err);

#endif
