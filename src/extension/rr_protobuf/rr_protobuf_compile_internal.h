/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PROTOBUF_COMPILE_INTERNAL_H
#define RR_PROTOBUF_COMPILE_INTERNAL_H

#include <stdbool.h>

#include "rr_protobuf_compile.h"
#include "rr_protobuf_limits.h"

/* The built-in files that a bundle may import. */
#define RR_PBC_WELLKNOWN_MAX 4u
#define RR_PBC_FILES_MAX (RR_PB_MAX_BUNDLE_FILES + RR_PBC_WELLKNOWN_MAX)

typedef struct {
	const char *path;
	const char *text;
} rr_pbc_wellknown_t;

size_t rr_pbc_wellknown_count(void);
const rr_pbc_wellknown_t *rr_pbc_wellknown_get(size_t i);

typedef struct {
	rr_pb_str_t path;
	rr_pb_str_t text;
	rr_pb_file_t *tree;
	uint64_t direct;  /* the files it imports, one bit each */
	uint64_t pub;     /* the files it imports with public */
	uint64_t visible; /* itself, its imports and what they import with public */
} rr_pbc_file_t;

/* A message or an enum. */
typedef struct {
	rr_pb_str_t qname;
	uint32_t file;
	const rr_pb_msg_t *msg; /* NULL for an enum */
	const rr_pb_enum_t *enm;
	int32_t *res; /* a message: per field, the symbol that its type name resolves to, or -1 */
} rr_pbc_sym_t;

typedef struct {
	const rr_pb_alloc_t *scratch;
	const rr_pb_alloc_t *out;
	rr_pb_error_t *err;
	const rr_pb_bundle_t *bundle;
	rr_pbc_file_t files[RR_PBC_FILES_MAX];
	uint32_t file_count;
	uint32_t bundle_count; /* the files of the bundle come first */
	rr_pbc_sym_t *syms;
	uint32_t sym_count;
	uint32_t *order; /* the symbols sorted by full name */
} rr_pbc_t;

#define RR_PBC_TRY(expr)                                                                           \
	do {                                                                                           \
		rr_pb_perr_t try_rc_ = (expr);                                                             \
		if (try_rc_ != RR_PB_PERR_OK) {                                                            \
			return try_rc_;                                                                        \
		}                                                                                          \
	} while (0)

rr_pb_perr_t rr_pbc_fail(rr_pbc_t *c, rr_pb_perr_t code, uint32_t file, uint32_t line, uint32_t col,
                         const char *text, rr_pb_str_t subject);

/* A cleared block from the allocator, or NULL after it records RR_PB_PERR_NOMEM. */
void *rr_pbc_new(rr_pbc_t *c, const rr_pb_alloc_t *a, size_t count, size_t size);

/* compile.c: parse the files, resolve the imports, set the masks. */
rr_pb_perr_t rr_pbc_load(rr_pbc_t *c);

/* compile_symbols.c */
rr_pb_perr_t rr_pbc_collect(rr_pbc_t *c);
rr_pb_perr_t rr_pbc_resolve_all(rr_pbc_t *c);
/* The symbol with the full name, or -1. */
int32_t rr_pbc_find(const rr_pbc_t *c, const char *name, size_t len);

/* compile_check.c: the rules for each message and enum of the bundle. */
rr_pb_perr_t rr_pbc_check(rr_pbc_t *c);

/* compile_build.c: the tables of the root message. */
rr_pb_perr_t rr_pbc_build(rr_pbc_t *c, int32_t root, rr_pb_schema_t **schema);

#endif
