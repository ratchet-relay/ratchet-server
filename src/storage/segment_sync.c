/* SPDX-License-Identifier: AGPL-3.0-only */

#include "storage_segment_internal.h"

rr_status_t rr_segment_sync(rr_segment_t *seg)
{
	if (seg->broken) {
		return RR_ERR_IO;
	}

	if (!seg->dirty) {
		return RR_OK;
	}

	rr_status_t st = rr_file_sync(&seg->file);

	if (st != RR_OK) {
		seg->broken = true;
		return st;
	}

	seg->dirty = false;
	return RR_OK;
}
