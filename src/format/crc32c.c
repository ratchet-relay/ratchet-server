/* SPDX-License-Identifier: Apache-2.0 */

#include <stdatomic.h>
#include <stdbool.h>

#include "ratchet/format/crc32c.h"
#include "ratchet/platform/cpu.h"

#include "format_crc32c_internal.h"

#ifdef RR_TEST_HOOKS
static rr_crc32c_impl_t g_force = RR_CRC32C_IMPL_AUTO;
static _Atomic uint64_t g_count[RR_CRC32C_IMPL_HARDWARE + 1];

rr_status_t rr_crc32c_test_force(rr_crc32c_impl_t impl)
{
	switch (impl) {
		case RR_CRC32C_IMPL_AUTO:
		case RR_CRC32C_IMPL_PORTABLE:
			break;
		case RR_CRC32C_IMPL_HARDWARE:
			if (!RR_CRC32C_HW || !rr_cpu_has_crc32c()) {
				return RR_ERR_UNIMPL;
			}

			break;
	}

	g_force = impl;
	return RR_OK;
}

uint64_t rr_crc32c_test_count(rr_crc32c_impl_t impl)
{
	return atomic_load_explicit(&g_count[impl], memory_order_relaxed);
}

#define CRC_COUNT(impl) atomic_fetch_add_explicit(&g_count[impl], 1, memory_order_relaxed)
#else
#define CRC_COUNT(impl) ((void) 0)
#endif

#if RR_CRC32C_HW
static bool use_hardware(void)
{
#ifdef RR_TEST_HOOKS
	if (g_force != RR_CRC32C_IMPL_AUTO) {
		return g_force == RR_CRC32C_IMPL_HARDWARE;
	}
#endif

	return rr_cpu_has_crc32c();
}
#endif

uint32_t rr_crc32c_update(uint32_t crc, const void *buf, size_t len)
{
#if RR_CRC32C_HW
	if (use_hardware()) {
		CRC_COUNT(RR_CRC32C_IMPL_HARDWARE);
		return rr_crc32c_hw_update(crc, buf, len);
	}
#endif

	CRC_COUNT(RR_CRC32C_IMPL_PORTABLE);
	return rr_crc32c_sw_update(crc, buf, len);
}

uint32_t rr_crc32c(const void *buf, size_t len)
{
	return rr_crc32c_update(0, buf, len);
}
