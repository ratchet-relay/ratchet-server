/* SPDX-License-Identifier: Apache-2.0 */

#include "format_crc32c_internal.h"

#if RR_CRC32C_HW

#include <string.h>

#if defined(__aarch64__)
#include <arm_acle.h>

#if defined(__ARM_FEATURE_CRC32)
#define CRC_TARGET
#elif defined(__clang__)
#define CRC_TARGET __attribute__((target("crc")))
#else
#define CRC_TARGET __attribute__((target("+crc")))
#endif

#define CRC_STEP8(c, v) __crc32cd((c), (v))
#define CRC_STEP1(c, b) __crc32cb((c), (b))
#else
#include <nmmintrin.h>

#define CRC_TARGET __attribute__((target("sse4.2")))
#define CRC_STEP8(c, v) ((uint32_t) _mm_crc32_u64((c), (v)))
#define CRC_STEP1(c, b) _mm_crc32_u8((c), (b))
#endif

CRC_TARGET uint32_t rr_crc32c_hw_update(uint32_t crc, const void *buf, size_t len)
{
	const uint8_t *p = buf;
	uint32_t c = ~crc;

	while (len >= 8) {
		uint64_t v;

		memcpy(&v, p, sizeof(v));
		c = CRC_STEP8(c, v);
		p += 8;
		len -= 8;
	}

	for (size_t i = 0; i < len; i++) {
		c = CRC_STEP1(c, p[i]);
	}

	return ~c;
}

#else

_Static_assert(!RR_CRC32C_HW, "no CRC-32C instructions in this build");

#endif
