/* SPDX-License-Identifier: Apache-2.0 */

#include "format_crc32c_internal.h"
#include "format_crc32c_table_internal.h"

static uint32_t load32le(const uint8_t *p)
{
	return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) |
	       ((uint32_t) p[3] << 24);
}

uint32_t rr_crc32c_sw_update(uint32_t crc, const void *buf, size_t len)
{
	const uint8_t *p = buf;
	uint32_t c = ~crc;

	while (len >= 8) {
		uint32_t lo = c ^ load32le(p);
		uint32_t hi = load32le(p + 4);

		c = rr_crc32c_table[7][lo & 0xFFu] ^ rr_crc32c_table[6][(lo >> 8) & 0xFFu] ^
		    rr_crc32c_table[5][(lo >> 16) & 0xFFu] ^ rr_crc32c_table[4][lo >> 24] ^
		    rr_crc32c_table[3][hi & 0xFFu] ^ rr_crc32c_table[2][(hi >> 8) & 0xFFu] ^
		    rr_crc32c_table[1][(hi >> 16) & 0xFFu] ^ rr_crc32c_table[0][hi >> 24];
		p += 8;
		len -= 8;
	}

	for (size_t i = 0; i < len; i++) {
		c = rr_crc32c_table[0][(c ^ p[i]) & 0xFFu] ^ (c >> 8);
	}

	return ~c;
}
