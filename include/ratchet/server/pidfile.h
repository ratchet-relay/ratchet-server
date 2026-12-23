/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PIDFILE_H
#define RR_PIDFILE_H

#include <stdint.h>

#include "ratchet/config/config.h"
#include "ratchet/core/status.h"
#include "ratchet/platform/file.h"

/* The lock file in each folder that rrd keeps its files in. */
#define RR_DATADIR_LOCK_NAME "rrd.lock"

/* The folders that are locked: the data directory, txlog_dir and data_dir. */
#define RR_STORAGE_LOCK_DIRS 3u

/* Fewer than RR_STORAGE_LOCK_DIRS files are held when two settings name the same folder. */
typedef struct rr_storage_lock {
	rr_file_t files[RR_STORAGE_LOCK_DIRS];
	uint32_t count;
} rr_storage_lock_t;

/*
 * Lock the data directory, txlog_dir and data_dir for this process. RR_ERR_EXISTS when another
 * process holds one of them. On failure nothing stays locked, and *setting and *dir name the folder
 * that failed. Keep the lock for the life of the process: rr_storage_unlock, or ending the process,
 * frees it.
 */
rr_status_t rr_storage_lock(const rr_global_config_t *g, rr_storage_lock_t *out,
                            const char **setting, const char **dir);
void rr_storage_unlock(rr_storage_lock_t *lock);

/*
 * RR_ERR_EXISTS when a running process holds the pid file at path. RR_ERR_INVALID when path is not
 * a regular file; a symlink is not followed. Creates nothing. An empty path, or no file, is RR_OK.
 */
rr_status_t rr_pidfile_check(const char *path);

/*
 * Write the id of this process to path and keep the file locked through *out until
 * rr_pidfile_remove. A file that no process holds is stale and is written over. RR_ERR_EXISTS when
 * a running process holds it, RR_ERR_INVALID when path is not a regular file. Empty path means no
 * pid file. On failure *out is closed.
 */
rr_status_t rr_pidfile_write(const char *path, rr_file_t *out);

/* Remove the pid file when it still names this process, then free its lock and close *f. */
void rr_pidfile_remove(const char *path, rr_file_t *f);

#endif
