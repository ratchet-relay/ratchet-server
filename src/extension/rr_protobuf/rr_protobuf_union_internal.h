/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PROTOBUF_UNION_INTERNAL_H
#define RR_PROTOBUF_UNION_INTERNAL_H

#include <stdbool.h>

#include "rr_protobuf_limits.h"
#include "rr_protobuf_union.h"

#define RR_PBU_NONE 0xFFFFFFFFu

#define RR_PBU_TRY(expr)                                                                           \
	do {                                                                                           \
		rr_pb_perr_t rr_pbu_rc = (expr);                                                           \
		if (rr_pbu_rc != RR_PB_PERR_OK) {                                                          \
			return rr_pbu_rc;                                                                      \
		}                                                                                          \
	} while (0)

/* A message of the union. The arrays grow in the scratch allocator and are never freed one by one.
 */
typedef struct {
	rr_pb_vfield_t *fields; /* sorted by number */
	rr_pb_crange_t *reserved;
	uint32_t count;
	uint32_t cap;
	uint32_t reserved_count;
	uint32_t reserved_cap;
	uint32_t groups; /* the oneof groups of the union message */
} rr_pbu_msg_t;

typedef struct {
	uint16_t *numbers; /* sorted */
	uint16_t *masks;
	rr_pb_crange_t *reserved;
	uint32_t count;
	uint32_t cap;
	uint32_t reserved_count;
	uint32_t reserved_cap;
} rr_pbu_enum_t;

typedef struct {
	const rr_pb_alloc_t *scratch;
	rr_pbu_msg_t *msgs;
	rr_pbu_enum_t *enums;
	uint32_t msg_count;
	uint32_t msg_cap;
	uint32_t plain_count; /* the messages without the map entries */
	uint32_t enum_count;
	uint32_t enum_cap;
	rr_pb_viol_list_t *viol;
	size_t bad; /* the violations so far, also when there is no list */
} rr_pbu_t;

#define RR_PBU_NO_GROUP 0xFFu

/* The oneof groups of one matched message: a group of the schema and the union group it matches. */
typedef struct {
	uint8_t n2u[RR_PB_MAX_ONEOFS];
	uint8_t u2n[RR_PB_MAX_ONEOFS];
} rr_pbu_groups_t;

/* A field of the schema that the union does not have yet. */
typedef struct {
	uint16_t msg;
	uint16_t field;
} rr_pbu_defer_t;

/*
 * The state of the merge of one schema. The fields that the union already has are merged first,
 * for every matched message. A new field is added only after that, so the match of a type never
 * depends on the order in which the fields are met.
 */
typedef struct {
	const rr_pb_schema_t *s;
	uint8_t slot;
	uint16_t bit;
	uint16_t *mmap;   /* a message of s to its union message + 1; 0 when not met yet */
	uint16_t *emap;   /* the same for enums */
	uint16_t *mclaim; /* a union message to the message of s that met it + 1 */
	uint16_t *eclaim;
	uint16_t *queue; /* the messages of s still to merge */
	uint32_t head;
	uint32_t tail;
	rr_pbu_groups_t *groups; /* per message of s */
	rr_pbu_defer_t *defer;
	uint32_t dhead;
	uint32_t dtail;
} rr_pbu_pass_t;

void *rr_pbu_take(const rr_pb_alloc_t *a, size_t count, size_t size);

/* Grow *mem from *cap items to the next size (first, then double) but not over max. */
rr_pb_perr_t rr_pbu_grow(const rr_pb_alloc_t *a, void **mem, uint32_t *cap, size_t size,
                         uint32_t first, uint32_t max);

void rr_pbu_viol(rr_pbu_t *w, const rr_pbu_pass_t *p, rr_pb_viol_code_t code, rr_pb_str_t name,
                 uint16_t number, bool in_enum, uint8_t old_kind, uint8_t new_kind);

bool rr_pbu_in_ranges(const rr_pb_crange_t *r, uint32_t n, uint32_t number);

rr_pb_perr_t rr_pbu_add_ranges(rr_pbu_t *w, rr_pb_crange_t **mem, uint32_t *count, uint32_t *cap,
                               const rr_pb_crange_t *src, uint32_t n);

/* A new union message. entry is true for the entry message of a map field. */
rr_pb_perr_t rr_pbu_new_msg(rr_pbu_t *w, uint32_t *idx);

/*
 * Match the type ni of the schema with the union type cand (RR_PBU_NONE: the field is new), and
 * set *out to the union type. *out is RR_PBU_NONE after a violation, which is recorded with the
 * name of the message and the number of the field that led here.
 */
rr_pb_perr_t rr_pbu_bind_msg(rr_pbu_t *w, rr_pbu_pass_t *p, uint32_t ni, uint32_t cand,
                             rr_pb_str_t site, uint16_t number, uint32_t *out);
rr_pb_perr_t rr_pbu_bind_enum(rr_pbu_t *w, rr_pbu_pass_t *p, uint32_t ei, uint32_t cand,
                              rr_pb_str_t site, uint16_t number, uint32_t *out);

/*
 * Merge the fields that the union has, and the values of an enum, of one matched pair. A field that
 * the union lacks goes to p->defer: rr_pbu_add_deferred adds it later.
 */
rr_pb_perr_t rr_pbu_merge_msg(rr_pbu_t *w, rr_pbu_pass_t *p, uint32_t ni, uint32_t ui);
rr_pb_perr_t rr_pbu_merge_enum(rr_pbu_t *w, rr_pbu_pass_t *p, uint32_t ei, uint32_t ui);
rr_pb_perr_t rr_pbu_add_deferred(rr_pbu_t *w, rr_pbu_pass_t *p, rr_pbu_defer_t d);

#endif
