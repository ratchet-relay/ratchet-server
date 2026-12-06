/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include "ratchet/platform/file.h"
#include "ratchet/platform/io_stats.h"

rr_status_t rr_file_sync(const rr_file_t *f)
{
#if defined(__APPLE__) && defined(F_FULLFSYNC)
	/* Plain fsync on macOS does not flush the drive cache. */
	if (fcntl(f->fd, F_FULLFSYNC) == 0) {
		RR_IO_COUNT_SYNC();
		return RR_OK;
	}
#endif

	while (fsync(f->fd) != 0) {
		if (errno != EINTR) {
			return RR_ERR_IO;
		}
	}

	RR_IO_COUNT_SYNC();
	return RR_OK;
}
