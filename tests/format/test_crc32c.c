/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/format/crc32c.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

int main(void)
{
	uint8_t zeros[32];
	uint8_t ones[32];

	memset(zeros, 0x00, sizeof(zeros));
	memset(ones, 0xFF, sizeof(ones));

	/* Vectors from RFC 3720 appendix B.4 and the standard check string. */
	CHECK(rr_crc32c("123456789", 9) == 0xE3069283u);
	CHECK(rr_crc32c(zeros, sizeof(zeros)) == 0x8A9136AAu);
	CHECK(rr_crc32c(ones, sizeof(ones)) == 0x62A8AB43u);
	CHECK(rr_crc32c("", 0) == 0);

	uint32_t part = rr_crc32c("1234", 4);

	CHECK(rr_crc32c_update(part, "56789", 5) == 0xE3069283u);

	puts("crc32c: ok");
	return 0;
}
