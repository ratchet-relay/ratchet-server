/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/endian.h"
#include "rr_bench.h"

#define STEP 0x9E3779B97F4A7C15ull

/* The SplitMix64 output function. It maps different inputs to different outputs. */
static uint64_t mix(uint64_t x)
{
	x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
	x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
	return x ^ (x >> 31);
}

void bench_data_id(uint64_t seed, uint64_t i, uint8_t id[RR_IDEM_KEY_BYTES])
{
	uint64_t a = mix(seed + (i + 1u) * STEP);

	rr_put_le64(id, a);
	rr_put_le64(id + 8, mix(a + STEP));
}

void bench_data_value(uint64_t seed, uint64_t i, uint8_t *out, size_t len)
{
	uint64_t x = mix(~seed + (i + 1u) * STEP);
	size_t pos = 0;

	for (; len - pos >= 8u; pos += 8u) {
		x += STEP;
		rr_put_le64(out + pos, mix(x));
	}

	for (uint64_t last = mix(x + STEP); pos < len; pos++) {
		out[pos] = (uint8_t) last;
		last >>= 8;
	}
}
