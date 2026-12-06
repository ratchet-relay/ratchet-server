/* SPDX-License-Identifier: AGPL-3.0-only */

#include "storage_txlog_internal.h"

static uint64_t bytes_after_first(const rr_txlog_t *log)
{
	uint64_t sum = 0;

	for (size_t i = 1; i < log->nfiles; i++) {
		sum += log->files[i].size;
	}

	return sum;
}

rr_status_t rr_txlog_compact(rr_txlog_t *log, uint64_t index, uint64_t retain_bytes,
                             uint64_t *total_bytes)
{
	if (log->broken) {
		return RR_ERR_IO;
	}

	uint64_t rest = bytes_after_first(log);
	rr_status_t st = RR_OK;

	while (st == RR_OK && log->nfiles > 1 && log->files[1].first_index <= index &&
	       rest >= retain_bytes) {
		st = rr_txlog_file_remove(log, 0);

		if (st == RR_OK) {
			rest = log->nfiles > 1 ? rest - log->files[0].size : 0;
		}
	}

	if (st != RR_OK) {
		log->broken = true;
		return st;
	}

	log->first_index = log->files[0].first_index;

	if (total_bytes != NULL) {
		*total_bytes = log->files[0].size + bytes_after_first(log);
	}

	return RR_OK;
}

rr_status_t rr_txlog_drop_before(rr_txlog_t *log, uint64_t index)
{
	return rr_txlog_compact(log, index, 0, NULL);
}
