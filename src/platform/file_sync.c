/* SPDX-License-Identifier: Apache-2.0 */

#if defined(__linux__)
#define _GNU_SOURCE /* sync_file_range */
#endif

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include "ratchet/core/macros.h"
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

rr_status_t rr_file_writeback(const rr_file_t *f, uint64_t off, uint64_t len)
{
#if defined(__linux__)
	while (sync_file_range(f->fd, (off_t) off, (off_t) len, SYNC_FILE_RANGE_WRITE) != 0) {
		if (errno != EINTR) {
			return errno == ENOSPC ? RR_ERR_NOSPACE : RR_ERR_IO;
		}
	}
#else
	RR_UNUSED(f);
	RR_UNUSED(off);
	RR_UNUSED(len);
#endif

	return RR_OK;
}
