/* SPDX-License-Identifier: Apache-2.0 */

#include <openssl/evp.h>

#include "ratchet/crypto/crypto.h"

static rr_status_t wrap_run(const uint8_t kek[RR_KEY_BYTES], int enc, const uint8_t *in,
                            size_t in_len, uint8_t *out, size_t out_len)
{
	rr_status_t st = RR_ERR_CRYPTO;
	EVP_CIPHER *cipher = EVP_CIPHER_fetch(NULL, "AES-256-WRAP", NULL);
	EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();

	if (cipher == NULL || ctx == NULL) {
		goto cleanup;
	}

	EVP_CIPHER_CTX_set_flags(ctx, EVP_CIPHER_CTX_FLAG_WRAP_ALLOW);

	int n = 0;
	int total = 0;

	if (EVP_CipherInit_ex2(ctx, cipher, kek, NULL, enc, NULL) != 1) {
		goto cleanup;
	}

	if (EVP_CipherUpdate(ctx, out, &n, in, (int) in_len) != 1) {
		goto cleanup;
	}

	total = n;

	if (EVP_CipherFinal_ex(ctx, out + total, &n) != 1) {
		goto cleanup;
	}

	total += n;

	if ((size_t) total == out_len) {
		st = RR_OK;
	}

cleanup:
	EVP_CIPHER_CTX_free(ctx);
	EVP_CIPHER_free(cipher);
	return st;
}

rr_status_t rr_crypto_wrap_key(const uint8_t kek[RR_KEY_BYTES], const uint8_t key[RR_KEY_BYTES],
                               uint8_t out[RR_WRAPPED_KEY_BYTES])
{
	return wrap_run(kek, 1, key, RR_KEY_BYTES, out, RR_WRAPPED_KEY_BYTES);
}

rr_status_t rr_crypto_unwrap_key(const uint8_t kek[RR_KEY_BYTES],
                                 const uint8_t in[RR_WRAPPED_KEY_BYTES], uint8_t key[RR_KEY_BYTES])
{
	uint8_t tmp[RR_WRAPPED_KEY_BYTES];
	rr_status_t st = wrap_run(kek, 0, in, RR_WRAPPED_KEY_BYTES, tmp, RR_KEY_BYTES);

	if (st == RR_OK) {
		for (size_t i = 0; i < RR_KEY_BYTES; i++) {
			key[i] = tmp[i];
		}
	}

	rr_crypto_cleanse(tmp, sizeof(tmp));
	return st;
}
