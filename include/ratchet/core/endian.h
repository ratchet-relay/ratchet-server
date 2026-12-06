/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_ENDIAN_H
#define RR_ENDIAN_H

#include <stdint.h>

/* Explicit byte shifts: results do not depend on host byte order or alignment. */

static inline void rr_put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t) (v & 0xFFu);
	p[1] = (uint8_t) (v >> 8);
}

static inline void rr_put_le32(uint8_t *p, uint32_t v)
{
	for (unsigned i = 0; i < 4; i++) {
		p[i] = (uint8_t) ((v >> (8u * i)) & 0xFFu);
	}
}

static inline void rr_put_le64(uint8_t *p, uint64_t v)
{
	for (unsigned i = 0; i < 8; i++) {
		p[i] = (uint8_t) ((v >> (8u * i)) & 0xFFu);
	}
}

static inline uint16_t rr_get_le16(const uint8_t *p)
{
	return (uint16_t) ((uint16_t) p[0] | (uint16_t) ((uint16_t) p[1] << 8));
}

static inline uint32_t rr_get_le32(const uint8_t *p)
{
	uint32_t v = 0;

	for (unsigned i = 0; i < 4; i++) {
		v |= (uint32_t) p[i] << (8u * i);
	}

	return v;
}

static inline uint64_t rr_get_le64(const uint8_t *p)
{
	uint64_t v = 0;

	for (unsigned i = 0; i < 8; i++) {
		v |= (uint64_t) p[i] << (8u * i);
	}

	return v;
}

#endif
