/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/format/crc32c.h"

#include "format_crc32c_table_internal.h"

uint32_t rr_crc32c_update(uint32_t crc, const void *buf, size_t len)
{
	const uint8_t *p = buf;
	uint32_t c = ~crc;

	for (size_t i = 0; i < len; i++) {
		c = rr_crc32c_table[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
	}

	return ~c;
}

uint32_t rr_crc32c(const void *buf, size_t len)
{
	return rr_crc32c_update(0, buf, len);
}
