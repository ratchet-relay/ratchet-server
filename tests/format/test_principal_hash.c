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

	/* Pins the algorithm: SHA-256 of "abc" starts with ba7816bf8f01cfea. */
	CHECK(rr_principal_hash((const uint8_t *) "abc", 3, a) == RR_OK);

	static const uint8_t want[RR_PRINCIPAL_HASH_BYTES] = {0xba, 0x78, 0x16, 0xbf,
	                                                      0x8f, 0x01, 0xcf, 0xea};

	CHECK(memcmp(a, want, sizeof(a)) == 0);

	/* The same name gives the same hash, another name another hash. */
	CHECK(rr_principal_hash((const uint8_t *) "spiffe://x/a", 12, b) == RR_OK);
	CHECK(rr_principal_hash((const uint8_t *) "spiffe://x/a", 12, c) == RR_OK);
	CHECK(memcmp(b, c, sizeof(b)) == 0);
	CHECK(rr_principal_hash((const uint8_t *) "spiffe://x/b", 12, c) == RR_OK);
	CHECK(memcmp(b, c, sizeof(b)) != 0);

	printf("principal_hash ok\n");
	return 0;
}
