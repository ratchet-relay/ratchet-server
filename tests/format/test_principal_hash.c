/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/format/principal_hash.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

int main(void)
{
	uint8_t a[RR_PRINCIPAL_HASH_BYTES];
	uint8_t b[RR_PRINCIPAL_HASH_BYTES];
	uint8_t c[RR_PRINCIPAL_HASH_BYTES];

	/* Pins the algorithm: the whole SHA-256 of "abc". */
	CHECK(rr_principal_hash((const uint8_t *) "abc", 3, a) == RR_OK);

	static const uint8_t want[RR_PRINCIPAL_HASH_BYTES] = {
	    0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
	    0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17,
	    0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
	static uint8_t big[2048];

	CHECK(memcmp(a, want, sizeof(a)) == 0);

	/* The same name gives the same hash, another name another hash. */
	CHECK(rr_principal_hash((const uint8_t *) "spiffe://x/a", 12, b) == RR_OK);
	CHECK(rr_principal_hash((const uint8_t *) "spiffe://x/a", 12, c) == RR_OK);
	CHECK(memcmp(b, c, sizeof(b)) == 0);
	CHECK(rr_principal_hash((const uint8_t *) "spiffe://x/b", 12, c) == RR_OK);
	CHECK(memcmp(b, c, sizeof(b)) != 0);

	/* A principal of the longest SPIFFE ID length hashes to the same size, and every byte counts.
	 */
	memset(big, 'a', sizeof(big));
	CHECK(rr_principal_hash(big, sizeof(big), b) == RR_OK);
	big[sizeof(big) - 1] = 'b';
	CHECK(rr_principal_hash(big, sizeof(big), c) == RR_OK);
	CHECK(memcmp(b, c, sizeof(b)) != 0);

	printf("principal_hash ok\n");
	return 0;
}
