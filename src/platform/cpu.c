/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/platform/cpu.h"

#if defined(__linux__) && defined(__aarch64__)
#include <sys/auxv.h>

#ifndef HWCAP_CRC32
#define HWCAP_CRC32 (1UL << 7)
#endif
#endif

bool rr_cpu_has_crc32c(void)
{
#if defined(__GNUC__) && defined(__x86_64__)
	return __builtin_cpu_supports("sse4.2") != 0;
#elif defined(__aarch64__) && defined(__APPLE__)
	return true;
#elif defined(__aarch64__) && defined(__linux__)
	return (getauxval(AT_HWCAP) & HWCAP_CRC32) != 0;
#else
	return false;
#endif
}
