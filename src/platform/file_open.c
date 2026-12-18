/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ratchet/platform/file.h"

rr_status_t rr_file_open(const char *path, unsigned flags, rr_file_t *out)
{
	int oflags = O_CLOEXEC;

	if ((flags & RR_FILE_READ) != 0 && (flags & RR_FILE_WRITE) != 0) {
		oflags |= O_RDWR;
	} else if ((flags & RR_FILE_WRITE) != 0) {
		oflags |= O_WRONLY;
	} else if ((flags & RR_FILE_READ) != 0) {
		oflags |= O_RDONLY;
	} else {
		return RR_ERR_INVALID;
	}

	if ((flags & RR_FILE_CREATE) != 0) {
		oflags |= O_CREAT;
	}

	if ((flags & RR_FILE_EXCL) != 0) {
		oflags |= O_EXCL;
	}

	int fd;

	do {
		fd = open(path, oflags, S_IRUSR | S_IWUSR);
	} while (fd < 0 && errno == EINTR);

	if (fd < 0 && (oflags & O_CREAT) != 0 && (errno == ENOSPC || errno == EDQUOT)) {
		return RR_ERR_NOSPACE;
	}

	if (fd < 0) {
		return errno == ENOENT ? RR_ERR_NOT_FOUND : RR_ERR_IO;
	}

	out->fd = fd;
	return RR_OK;
}

void rr_file_close(rr_file_t *f)
{
	if (f->fd >= 0) {
		close(f->fd);
		f->fd = -1;
	}
}

rr_status_t rr_file_unlink(const char *path)
{
	if (unlink(path) != 0) {
		return errno == ENOENT ? RR_ERR_NOT_FOUND : RR_ERR_IO;
	}

	return RR_OK;
}
