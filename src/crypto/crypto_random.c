/* SPDX-License-Identifier: Apache-2.0 */

#include <limits.h>

#include <openssl/crypto.h>
#include <openssl/rand.h>

#include "ratchet/crypto/crypto.h"

rr_status_t rr_crypto_random(void *buf, size_t len)
{
	if (len > INT_MAX) {
		return RR_ERR_INVALID;
	}

	if (len == 0) {
		return RR_OK;
	}

	return RAND_bytes((unsigned char *) buf, (int) len) == 1 ? RR_OK : RR_ERR_CRYPTO;
}

void rr_crypto_cleanse(void *buf, size_t len)
{
	OPENSSL_cleanse(buf, len);
}
