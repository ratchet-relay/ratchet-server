/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <stdio.h>

#include "ratchet/platform/file.h"

rr_status_t rr_file_rename(const char *from, const char *to)
{
	if (rename(from, to) != 0) {
		return errno == ENOENT ? RR_ERR_NOT_FOUND : RR_ERR_IO;
	}

	return RR_OK;
}
