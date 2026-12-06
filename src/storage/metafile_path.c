/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "storage_metafile_internal.h"

rr_status_t rr_meta_path(char *buf, size_t cap, const char *dir, const char *name)
{
	if (strlen(dir) > RR_META_DIR_MAX) {
		return RR_ERR_INVALID;
	}

	int n = snprintf(buf, cap, "%s/%s", dir, name);

	return (n > 0 && (size_t) n < cap) ? RR_OK : RR_ERR_INVALID;
}
