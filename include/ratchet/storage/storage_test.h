/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_STORAGE_TEST_H
#define RR_STORAGE_TEST_H

#ifdef RR_TEST_HOOKS
/* Tests only: the nth next block open of a scan fails as when OpenSSL fails. 0: none. */
void rr_storage_test_fail_block_open(unsigned nth);
#endif

#endif
