/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PROTOBUF_SET_H
#define RR_PROTOBUF_SET_H

#include <stdint.h>

#include "rr_protobuf_blob.h"
#include "rr_protobuf_limits.h"
#include "rr_protobuf_union.h"

/*
 * The accepted versions of a topic as one validation table. A version is accepted when it is
 * active or deprecated. Slot i of the table is the i-th accepted version, oldest first, so the
 * version bit i of the validator maps to versions[i]. The first file of a bundle is its root file.
 */

typedef struct {
	rr_pb_vtable_t *table; /* NULL when no version is accepted */
	uint8_t slot_count;
	uint32_t versions[RR_PB_MAX_VERSIONS]; /* the version number of each slot */
} rr_pb_set_t;

/* Why a build failed. viol.items belongs to the caller and may be NULL with cap 0. */
typedef struct {
	rr_pb_error_t err; /* a compile error: the code is not RR_PB_PERR_OK */
	uint32_t version;  /* the version number that the failure is about */
	rr_pb_viol_list_t viol;
} rr_pb_diag_t;

/*
 * Compile the accepted versions of blob, then extra (may be NULL) as the newest one, and merge
 * them. The table is in out. scratch holds the schemas and the parse trees: free it after the call
 * and after the diagnostic is read, because err and viol point into it and into the sources. A
 * compile error gives its code, a rule that a version breaks gives RR_PB_PERR_COMPAT, and more
 * than RR_PB_MAX_VERSIONS accepted versions give RR_PB_PERR_LIMIT. diag may be NULL.
 */
rr_pb_perr_t rr_pb_set_build(const rr_pb_alloc_t *out, const rr_pb_alloc_t *scratch,
                             const rr_pb_blob_t *blob, const rr_pb_ver_t *extra, rr_pb_set_t *set,
                             rr_pb_diag_t *diag);

#endif
