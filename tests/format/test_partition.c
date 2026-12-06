/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/format/partition.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define PARTS 8u
#define SAMPLES 8000u

int main(void)
{
	uint8_t zero[RR_IDEM_KEY_BYTES] = {0};
	uint8_t seq[RR_IDEM_KEY_BYTES] = {0};
	uint32_t hits[PARTS] = {0};

	/* Pins the algorithm: a change here breaks every stored partition mapping. */
	uint8_t ramp[RR_IDEM_KEY_BYTES];

	for (uint8_t i = 0; i < RR_IDEM_KEY_BYTES; i++) {
		ramp[i] = (uint8_t) (i + 1u);
	}

	CHECK(rr_partition_hash(zero) == 0x88201fb9e8df7bdcull);
	CHECK(rr_partition_hash(ramp) == 0xe7ecfb4f89ec9fdaull);
	CHECK(rr_partition_for(ramp, 1000) == (uint32_t) (0xe7ecfb4f89ec9fdaull % 1000u));
	CHECK(rr_partition_for(zero, 1) == 0);

	for (uint32_t i = 0; i < SAMPLES; i++) {
		seq[15] = (uint8_t) (i & 0xFFu);
		seq[14] = (uint8_t) (i >> 8);

		uint32_t p = rr_partition_for(seq, PARTS);

		CHECK(p < PARTS);
		CHECK(p == rr_partition_for(seq, PARTS));
		hits[p]++;
	}

	for (uint32_t p = 0; p < PARTS; p++) {
		CHECK(hits[p] > SAMPLES / PARTS / 2 && hits[p] < SAMPLES / PARTS * 2);
	}

	puts("partition ok");
	return 0;
}
