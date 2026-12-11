/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_CLIENT_TEST_H
#define RR_CLIENT_TEST_H

#include <stdint.h>

/*
 * Tests only: librr_client has this function only in a build with RR_TEST_HOOKS, which is never
 * installed. The bytes the library holds now through its own allocator, in every connection and
 * consumer of the process. Memory of OpenSSL is not counted. Safe from any thread.
 */
uint64_t rrc_test_memory_in_use(void);

#endif
