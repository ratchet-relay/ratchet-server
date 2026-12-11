/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/client/rr_client_test.h"
#include "ratchet/core/mem.h"

uint64_t rrc_test_memory_in_use(void)
{
	rr_mem_stats_t stats;

	rr_mem_get_total_stats(&stats);
	return stats.used_bytes;
}
