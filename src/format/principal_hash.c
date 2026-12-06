/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/format/principal_hash.h"
#include "ratchet/crypto/crypto.h"

_Static_assert(RR_PRINCIPAL_HASH_BYTES == RR_SHA256_BYTES, "the owner is the whole digest");

rr_status_t rr_principal_hash(const uint8_t *principal, size_t len,
                              uint8_t out[RR_PRINCIPAL_HASH_BYTES])
{
	return rr_crypto_sha256(principal, len, out);
}
