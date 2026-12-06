/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/platform/dir.h"
#include "storage_txlog_internal.h"

rr_status_t rr_txlog_sync(rr_txlog_t *log)
{
	if (log->broken) {
		return RR_ERR_IO;
	}

	rr_status_t st = RR_OK;

	for (size_t i = 0; st == RR_OK && i < log->nfiles; i++) {
		if (log->files[i].dirty) {
			st = rr_file_sync(&log->files[i].file);
			log->files[i].dirty = st != RR_OK;
		}
	}

	if (st == RR_OK && log->dir_dirty) {
		st = rr_dir_sync(log->dir);
		log->dir_dirty = st != RR_OK;
	}

	if (st != RR_OK) {
		log->broken = true;
		return st;
	}

	log->synced_index = log->last_index;
	return RR_OK;
}
