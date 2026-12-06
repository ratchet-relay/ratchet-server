/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/format/partition.h"

#define FNV_OFFSET 0xcbf29ce484222325ull
#define FNV_PRIME 0x100000001b3ull

uint64_t rr_partition_hash(const uint8_t id[RR_IDEM_KEY_BYTES])
{
	uint64_t h = FNV_OFFSET;

	for (size_t i = 0; i < RR_IDEM_KEY_BYTES; i++) {
		h ^= id[i];
		h *= FNV_PRIME;
	}

	return h ^ (h >> 32);
}

uint32_t rr_partition_for(const uint8_t id[RR_IDEM_KEY_BYTES], uint32_t count)
{
	return (uint32_t) (rr_partition_hash(id) % count);
}
