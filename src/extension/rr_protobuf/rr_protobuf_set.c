/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "rr_protobuf_set.h"

static rr_pb_perr_t compile_one(const rr_pb_alloc_t *scratch, const rr_pb_ver_t *v,
                                const rr_pb_schema_t **out, rr_pb_diag_t *diag)
{
	rr_pb_bundle_t bundle = {v->files, v->file_count, 0, v->root};
	rr_pb_schema_t *schema = NULL;
	rr_pb_error_t err;
	rr_pb_perr_t rc = rr_pb_compile(scratch, scratch, &bundle, &schema, &err);

	if (rc != RR_PB_PERR_OK) {
		if (diag != NULL) {
			diag->err = err;
			diag->version = v->number;
		}

		return rc;
	}

	*out = schema;
	return RR_PB_PERR_OK;
}

static void note_violation(const rr_pb_set_t *set, rr_pb_diag_t *diag)
{
	if (diag != NULL && diag->viol.count > 0 && diag->viol.items != NULL) {
		diag->version = set->versions[diag->viol.items[0].slot];
	}
}

rr_pb_perr_t rr_pb_set_build(const rr_pb_alloc_t *out, const rr_pb_alloc_t *scratch,
                             const rr_pb_blob_t *blob, const rr_pb_ver_t *extra, rr_pb_set_t *set,
                             rr_pb_diag_t *diag)
{
	const rr_pb_schema_t *schemas[RR_PB_MAX_VERSIONS];
	size_t count = 0;

	memset(set, 0, sizeof(*set));

	if (diag != NULL) {
		memset(&diag->err, 0, sizeof(diag->err));
		diag->version = 0;
		diag->viol.count = 0;
		diag->viol.total = 0;
	}

	for (size_t i = 0; i <= blob->count; i++) {
		const rr_pb_ver_t *v = i < blob->count ? &blob->versions[i] : extra;

		if (v == NULL || (i < blob->count && v->state == RR_PB_VS_RETIRED)) {
			continue;
		}

		if (count == RR_PB_MAX_VERSIONS) {
			if (diag != NULL) {
				diag->version = v->number;
			}

			return RR_PB_PERR_LIMIT;
		}

		rr_pb_perr_t rc = compile_one(scratch, v, &schemas[count], diag);

		if (rc != RR_PB_PERR_OK) {
			return rc;
		}

		set->versions[count++] = v->number;
	}

	set->slot_count = (uint8_t) count;

	if (count == 0) {
		return RR_PB_PERR_OK;
	}

	rr_pb_perr_t rc = rr_pb_vtable_merge(out, scratch, schemas, count, &set->table,
	                                     diag != NULL ? &diag->viol : NULL);

	if (rc != RR_PB_PERR_OK) {
		set->slot_count = 0;
		note_violation(set, diag);
	}

	return rc;
}
