#include <string.h>

#include "ratchet/crypto/crypto.h"
#include "ratchet/format/principal_hash.h"

rr_status_t rr_principal_hash(const uint8_t *principal, size_t len,
                              uint8_t out[RR_PRINCIPAL_HASH_BYTES])
{
	uint8_t digest[RR_SHA256_BYTES];
	rr_status_t st = rr_crypto_sha256(principal, len, digest);

	if (st != RR_OK) {
		return st;
	}

	memcpy(out, digest, RR_PRINCIPAL_HASH_BYTES);
	return RR_OK;
}
