/* SPDX-License-Identifier: AGPL-3.0-only */

#include "storage_txlog_internal.h"

rr_status_t rr_txlog_install(const rr_txlog_config_t *cfg, uint64_t index, uint64_t term)
{
	rr_txlog_t *log = NULL;

	if (index == 0 || term == 0) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_txlog_open(cfg, &log);

	if (st != RR_OK) {
		return st;
	}

	if (log->nfiles != 0) {
		rr_txlog_close(log);
		return RR_ERR_CONFLICT;
	}

	st = rr_txlog_file_create(log, index + 1u, term);

	if (st == RR_OK) {
		log->first_index = index + 1u;
		log->last_index = index;
		log->last_term = term;
		st = rr_txlog_sync(log);
	}

	rr_txlog_close(log);
	return st;
}
