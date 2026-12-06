/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_TXN_STAMP_H
#define RR_TXN_STAMP_H

#include <stdint.h>

#include "ratchet/core/status.h"

/*
 * Commit times that always go up: two entries never share a time, so the time names the entry.
 * A consumer finds the end of a transaction in a topic by a change of the time. The thread that
 * proposes log entries owns the stamp and takes the time before it encodes the payload, so the time
 * is inside the bytes that replicate.
 */
typedef struct rr_txn_stamp {
	uint64_t last_us;
} rr_txn_stamp_t;

/* A restart passes the last commit time of the log: the larger of the checkpoint and the replay. */
void rr_txn_stamp_init(rr_txn_stamp_t *s, uint64_t last_commit_ts_us);

/* The wall clock in microseconds, or the last time plus one if the clock did not move on. */
rr_status_t rr_txn_stamp_next(rr_txn_stamp_t *s, uint64_t *ts_us);

#endif
