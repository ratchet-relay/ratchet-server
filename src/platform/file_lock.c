/* SPDX-License-Identifier: Apache-2.0 */

#define _DEFAULT_SOURCE

#include <errno.h>
#include <sys/file.h>
#include <unistd.h>

#include "ratchet/platform/file.h"

rr_status_t rr_file_lock_try(const rr_file_t *f)
{
	if (flock(f->fd, LOCK_EX | LOCK_NB) == 0) {
		return RR_OK;
	}

	return errno == EWOULDBLOCK ? RR_ERR_EXISTS : RR_ERR_IO;
}

uint32_t rr_process_id(void)
{
	return (uint32_t) getpid();
}
