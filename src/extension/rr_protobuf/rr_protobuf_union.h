/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PROTOBUF_UNION_H
#define RR_PROTOBUF_UNION_H

#include <stddef.h>
#include <stdint.h>

#include "rr_protobuf_vtable.h"

/*
 * The union table: the compiled schemas of the accepted versions, oldest first, merged into one
 * validation table. Schema i is the version bit i. Each schema is checked against the union of
 * the schemas before it. A type is matched by the field numbers that lead to it from the root,
 * never by name. One owner thread.
 */

typedef enum {
	RR_PB_VIOL_FIELD_TYPE = 1, /* the kind of a field changed, also a map and a repeated message */
	RR_PB_VIOL_CARDINALITY,    /* a singular field became repeated, or the other way */
	RR_PB_VIOL_ONEOF,          /* a field moved into or out of a oneof, or the groups changed */
	RR_PB_VIOL_TYPE_MERGE,     /* two types of one version became one type, or one became two */
	RR_PB_VIOL_REMOVED,        /* a number of an accepted version is neither used nor reserved */
	RR_PB_VIOL_RESERVED,       /* a number that an accepted version reserved is used again */
	RR_PB_VIOL_LIMIT           /* the union is over a limit of the table */
} rr_pb_viol_code_t;

typedef struct {
	rr_pb_viol_code_t code;
	rr_pb_str_t name; /* the full name of the message or enum of the schema that breaks the rule */
	uint16_t number;  /* the field or enum number; 0 when the violation is about the type */
	uint8_t slot;     /* the schema that breaks the rule: its index in the input */
	uint8_t in_enum;  /* 1 when the number is an enum value */
	uint8_t old_kind; /* FIELD_TYPE: the kind in the union, as rr_pb_cfield_t.kind */
	uint8_t new_kind; /* FIELD_TYPE: the kind in the new schema */
} rr_pb_viol_t;

/* The caller owns items. count is the entries filled (at most cap), total is every violation. */
typedef struct {
	rr_pb_viol_t *items;
	size_t cap;
	size_t count;
	size_t total;
} rr_pb_viol_list_t;

/*
 * Merge count schemas (1 to 16) into one table in alloc. scratch holds the working tables: free it
 * all after the call. The schemas must outlive the violations, which point at their names. A
 * schema that breaks a rule gives RR_PB_PERR_COMPAT and fills viol (it may be NULL); the check
 * stops after the first schema with a violation. More than 16 schemas give RR_PB_PERR_LIMIT.
 * *out is NULL on every error.
 */
rr_pb_perr_t rr_pb_vtable_merge(const rr_pb_alloc_t *alloc, const rr_pb_alloc_t *scratch,
                                const rr_pb_schema_t *const *schemas, size_t count,
                                rr_pb_vtable_t **out, rr_pb_viol_list_t *viol);

#endif
