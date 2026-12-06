/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PIDFILE_H
#define RR_PIDFILE_H

#include "ratchet/core/status.h"
#include "ratchet/platform/file.h"

/* The lock file in the data directory. */
#define RR_DATADIR_LOCK_NAME "rrd.lock"

/*
 * Lock the data directory for this process. RR_ERR_EXISTS when another process holds it. Keep the
 * handle open for the life of the process: closing it, or ending the process, frees the lock.
 */
rr_status_t rr_datadir_lock(const char *datadir, rr_file_t *out);
void rr_datadir_unlock(rr_file_t *f);

/* Write the id of this process to path, replacing a stale file. Empty path means no pid file. */
rr_status_t rr_pidfile_write(const char *path);

/* Remove the pid file when it still names this process. */
void rr_pidfile_remove(const char *path);

#endif
