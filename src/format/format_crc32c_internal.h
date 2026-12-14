/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_FORMAT_CRC32C_INTERNAL_H
#define RR_FORMAT_CRC32C_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

/* The instructions take their input little-endian, as 8-byte loads on these CPUs give it. */
#if defined(__GNUC__) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ &&   \
    (defined(__aarch64__) || defined(__x86_64__))
#define RR_CRC32C_HW 1
#else
#define RR_CRC32C_HW 0
#endif

uint32_t rr_crc32c_sw_update(uint32_t crc, const void *buf, size_t len);

#if RR_CRC32C_HW
/* Only on a CPU where rr_cpu_has_crc32c() is true. */
uint32_t rr_crc32c_hw_update(uint32_t crc, const void *buf, size_t len);
#endif

#endif
