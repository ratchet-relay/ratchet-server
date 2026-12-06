/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/txn/stamp.h"
#include "ratchet/platform/clock.h"

void rr_txn_stamp_init(rr_txn_stamp_t *s, uint64_t last_commit_ts_us)
{
	s->last_us = last_commit_ts_us;
}

rr_status_t rr_txn_stamp_next(rr_txn_stamp_t *s, uint64_t *ts_us)
{
	uint64_t now;
	rr_status_t st = rr_clock_realtime_us(&now);

	if (st != RR_OK) {
		return st;
	}

	s->last_us = now > s->last_us ? now : s->last_us + 1u;

	*ts_us = s->last_us;

	return RR_OK;
}
