/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>

#include "ratchet/platform/clock.h"
#include "ratchet/txn/stamp.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

int main(void)
{
	rr_txn_stamp_t s;
	uint64_t before;
	uint64_t a;
	uint64_t b;

	CHECK(rr_clock_realtime_us(&before) == RR_OK);
	rr_txn_stamp_init(&s, 0);
	CHECK(rr_txn_stamp_next(&s, &a) == RR_OK && a >= before);
	CHECK(rr_txn_stamp_next(&s, &b) == RR_OK && b > a);

	uint64_t future = before + 3600ull * 1000000ull;

	rr_txn_stamp_init(&s, future);
	CHECK(rr_txn_stamp_next(&s, &a) == RR_OK && a == future + 1u);
	CHECK(rr_txn_stamp_next(&s, &b) == RR_OK && b == future + 2u);

	puts("stamp ok");
	return 0;
}
