/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/crypto/crypto.h"

rr_status_t rr_crypto_seal(const uint8_t kek[RR_KEY_BYTES], const void *aad, size_t aad_len,
                           const void *in, size_t len, uint8_t *out)
{
	uint8_t key[RR_KEY_BYTES];
	rr_aead_t *aead = NULL;
	uint8_t *nonce = out + RR_WRAPPED_KEY_BYTES;
	uint8_t *body = nonce + RR_AEAD_NONCE_BYTES;
	rr_status_t st = rr_crypto_random(key, sizeof(key));

	if (st != RR_OK) {
		goto cleanup;
	}

	st = rr_crypto_wrap_key(kek, key, out);

	if (st != RR_OK) {
		goto cleanup;
	}

	st = rr_crypto_random(nonce, RR_AEAD_NONCE_BYTES);

	if (st != RR_OK) {
		goto cleanup;
	}

	st = rr_aead_create(key, &aead);

	if (st != RR_OK) {
		goto cleanup;
	}

	st = rr_aead_seal(aead, nonce, aad, aad_len, in, len, body, body + len);

cleanup:
	rr_aead_destroy(aead);
	rr_crypto_cleanse(key, sizeof(key));
	return st;
}

rr_status_t rr_crypto_unseal(const uint8_t kek[RR_KEY_BYTES], const void *aad, size_t aad_len,
                             const uint8_t *in, size_t in_len, void *out)
{
	uint8_t key[RR_KEY_BYTES];
	rr_aead_t *aead = NULL;

	if (in_len < RR_SEALED_OVERHEAD) {
		return RR_ERR_CORRUPT;
	}

	size_t len = in_len - RR_SEALED_OVERHEAD;
	const uint8_t *nonce = in + RR_WRAPPED_KEY_BYTES;
	const uint8_t *body = nonce + RR_AEAD_NONCE_BYTES;
	rr_status_t st = rr_crypto_unwrap_key(kek, in, key);

	if (st != RR_OK) {
		goto cleanup;
	}

	st = rr_aead_create(key, &aead);

	if (st != RR_OK) {
		goto cleanup;
	}

	st = rr_aead_open(aead, nonce, aad, aad_len, body, len, body + len, out);

cleanup:
	if (st != RR_OK) {
		rr_crypto_cleanse(out, len);
	}

	rr_aead_destroy(aead);
	rr_crypto_cleanse(key, sizeof(key));
	return st;
}
