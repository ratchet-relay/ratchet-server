/* SPDX-License-Identifier: Apache-2.0 */

#define _DEFAULT_SOURCE

#include <errno.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ratchet/platform/file.h"

rr_status_t rr_file_lock_try(const rr_file_t *f)
{
	if (flock(f->fd, LOCK_EX | LOCK_NB) == 0) {
		return RR_OK;
	}

	return errno == EWOULDBLOCK ? RR_ERR_EXISTS : RR_ERR_IO;
}

rr_status_t rr_file_same(const rr_file_t *a, const rr_file_t *b, bool *same)
{
	struct stat sa;
	struct stat sb;

	if (fstat(a->fd, &sa) != 0 || fstat(b->fd, &sb) != 0) {
		return RR_ERR_IO;
	}

	*same = sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
	return RR_OK;
}

uint32_t rr_process_id(void)
{
	return (uint32_t) getpid();
}
