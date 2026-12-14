/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_CRC32C_H
#define RR_CRC32C_H

#include <stddef.h>
#include <stdint.h>

/* CRC-32C (Castagnoli). Pass the previous result as crc to continue over more data. */
uint32_t rr_crc32c_update(uint32_t crc, const void *buf, size_t len);
uint32_t rr_crc32c(const void *buf, size_t len);

#ifdef RR_TEST_HOOKS
#include "ratchet/core/status.h"

typedef enum rr_crc32c_impl {
	RR_CRC32C_IMPL_AUTO,     /* hardware when the CPU has it, else portable */
	RR_CRC32C_IMPL_PORTABLE, /* slicing-by-8 tables */
	RR_CRC32C_IMPL_HARDWARE  /* ARMv8 CRC or SSE4.2 */
} rr_crc32c_impl_t;

/* Tests only, while no other thread computes a CRC. RR_ERR_UNIMPL: no CRC instructions here. */
rr_status_t rr_crc32c_test_force(rr_crc32c_impl_t impl);
/* Tests only: how many CRCs impl (PORTABLE or HARDWARE) computed in this process. AUTO: 0. */
uint64_t rr_crc32c_test_count(rr_crc32c_impl_t impl);
#endif

#endif
