/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <unistd.h>

#include "ratchet/platform/file.h"

rr_status_t rr_file_link(const char *existing, const char *link_path)
{
	if (link(existing, link_path) != 0) {
		if (errno == EEXIST) {
			return RR_ERR_EXISTS;
		}

		return errno == ENOENT ? RR_ERR_NOT_FOUND : RR_ERR_IO;
	}

	return RR_OK;
}
