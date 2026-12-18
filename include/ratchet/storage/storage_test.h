/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_STORAGE_TEST_H
#define RR_STORAGE_TEST_H

#ifdef RR_TEST_HOOKS
#include <stdbool.h>

#include "ratchet/storage/txlog.h"

/* Tests only: the nth next block open of a scan fails as when OpenSSL fails. 0: none. */
void rr_storage_test_fail_block_open(unsigned nth);
/*
 * Tests only: the nth next segment block write or fsync fails with st and writes nothing. 0: none.
 * Any thread.
 */
void rr_storage_test_segment_fail(unsigned nth, rr_status_t st);
/* Tests only: while full is set, every new file of the log finds the disk full. Any thread. */
void rr_storage_test_txlog_full(rr_txlog_t *log, bool full);
#endif

#endif
