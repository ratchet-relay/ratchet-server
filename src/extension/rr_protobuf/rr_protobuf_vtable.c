/* SPDX-License-Identifier: AGPL-3.0-only */

#include "rr_protobuf_union.h"

rr_pb_perr_t rr_pb_vtable_build(const rr_pb_alloc_t *alloc, const rr_pb_alloc_t *scratch,
                                const rr_pb_schema_t *schema, rr_pb_vtable_t **out)
{
	return rr_pb_vtable_merge(alloc, scratch, &schema, 1, out, NULL);
}
