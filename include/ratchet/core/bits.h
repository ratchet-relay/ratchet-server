/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_BITS_H
#define RR_BITS_H

#include <stdint.h>

/* Returns floor(log2(v)). Returns 0 for v == 0. */
static inline unsigned rr_log2_u64(uint64_t v)
{
#if defined(__GNUC__)
	return v == 0 ? 0u : 63u - (unsigned) __builtin_clzll(v);
#else
	unsigned r = 0;

	while (v >>= 1) {
		r++;
	}

	return r;
#endif
}

#endif
