/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "ratchet/platform/file.h"

#if defined(__APPLE__)

static rr_status_t reserve(const rr_file_t *f, uint64_t len)
{
	fstore_t fs;

	fs.fst_flags = F_ALLOCATECONTIG;
	fs.fst_posmode = F_PEOFPOSMODE;
	fs.fst_offset = 0;
	fs.fst_length = (off_t) len;
	fs.fst_bytesalloc = 0;

	if (fcntl(f->fd, F_PREALLOCATE, &fs) == -1) {
		fs.fst_flags = F_ALLOCATEALL;

		if (fcntl(f->fd, F_PREALLOCATE, &fs) == -1) {
			return errno == ENOSPC ? RR_ERR_NOSPACE : RR_ERR_IO;
		}
	}

	return ftruncate(f->fd, (off_t) len) == 0 ? RR_OK : RR_ERR_IO;
}

#else

static rr_status_t reserve(const rr_file_t *f, uint64_t len)
{
	int rc;

	do {
		rc = posix_fallocate(f->fd, 0, (off_t) len);
	} while (rc == EINTR);

	if (rc == 0) {
		return RR_OK;
	}

	return rc == ENOSPC || rc == EDQUOT ? RR_ERR_NOSPACE : RR_ERR_IO;
}

#endif

rr_status_t rr_file_prealloc(const rr_file_t *f, uint64_t len)
{
	struct stat sb;

	if (len > (uint64_t) INT64_MAX) {
		return RR_ERR_INVALID;
	}

	if (fstat(f->fd, &sb) != 0 || sb.st_size < 0) {
		return RR_ERR_IO;
	}

	if ((uint64_t) sb.st_size >= len) {
		return RR_OK;
	}

	return reserve(f, len);
}
