/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_LOGFILE_H
#define RR_LOGFILE_H

#include "ratchet/core/status.h"

#define RR_LOGFILE_PATH_MAX 1024u

/*
 * Send standard error to a log file, so every log line and every extension line lands there. The
 * file and its missing folders are made. The file is opened for append with mode 0640 (less the
 * umask). Call it once, before other threads log. RR_ERR_IO when the file cannot be opened.
 */
rr_status_t rr_logfile_open(const char *path);

/*
 * Open the same path again and put it in place of the old file, which log rotation has moved. On
 * failure the old file stays in use. RR_ERR_NOT_FOUND when no log file is open. Call it from one
 * thread at a time.
 */
rr_status_t rr_logfile_reopen(void);

/* The path given to rr_logfile_open, or NULL. */
const char *rr_logfile_path(void);

#endif
