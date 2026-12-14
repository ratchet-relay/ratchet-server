/* SPDX-License-Identifier: Apache-2.0 */

#include <limits.h>
#include <string.h>

#include <openssl/evp.h>

#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"

struct rr_aead {
	EVP_CIPHER_CTX *enc;
	EVP_CIPHER_CTX *dec;
};

static EVP_CIPHER_CTX *make_ctx(const uint8_t key[RR_KEY_BYTES], int enc)
{
	EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();

	if (ctx != NULL && EVP_CipherInit_ex2(ctx, EVP_aes_256_gcm(), key, NULL, enc, NULL) != 1) {
		EVP_CIPHER_CTX_free(ctx);
		return NULL;
	}

	return ctx;
}

rr_status_t rr_aead_create(const uint8_t key[RR_KEY_BYTES], rr_aead_t **out)
{
	rr_aead_t *a = RR_NEW(RR_MEM_CRYPTO, rr_aead_t);

	if (a == NULL) {
		return RR_ERR_NOMEM;
	}

	a->enc = make_ctx(key, 1);
	a->dec = make_ctx(key, 0);

	if (a->enc == NULL || a->dec == NULL) {
		rr_aead_destroy(a);
		return RR_ERR_CRYPTO;
	}

	*out = a;
	return RR_OK;
}

void rr_aead_destroy(rr_aead_t *aead)
{
	if (aead == NULL) {
		return;
	}

	EVP_CIPHER_CTX_free(aead->enc);
	EVP_CIPHER_CTX_free(aead->dec);
	rr_free(aead);
}

rr_status_t rr_aead_seal(rr_aead_t *aead, const uint8_t nonce[RR_AEAD_NONCE_BYTES], const void *aad,
                         size_t aad_len, const void *in, size_t len, void *out,
                         uint8_t tag[RR_AEAD_TAG_BYTES])
{
	if (len > INT_MAX || aad_len > INT_MAX) {
		return RR_ERR_INVALID;
	}

	EVP_CIPHER_CTX *ctx = aead->enc;
	int n = 0;

	if (EVP_CipherInit_ex2(ctx, NULL, NULL, nonce, 1, NULL) != 1) {
		return RR_ERR_CRYPTO;
	}

	if (aad_len > 0 && EVP_EncryptUpdate(ctx, NULL, &n, aad, (int) aad_len) != 1) {
		return RR_ERR_CRYPTO;
	}

	if (len > 0 && EVP_EncryptUpdate(ctx, out, &n, in, (int) len) != 1) {
		return RR_ERR_CRYPTO;
	}

	uint8_t fin[16];

	if (EVP_EncryptFinal_ex(ctx, fin, &n) != 1) {
		return RR_ERR_CRYPTO;
	}

	if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, RR_AEAD_TAG_BYTES, tag) != 1) {
		return RR_ERR_CRYPTO;
	}

	return RR_OK;
}

rr_status_t rr_aead_open_auth(rr_aead_t *aead, const uint8_t nonce[RR_AEAD_NONCE_BYTES],
                              const void *aad, size_t aad_len, const void *in, size_t len,
                              const uint8_t tag[RR_AEAD_TAG_BYTES], void *out)
{
	if (len > INT_MAX || aad_len > INT_MAX) {
		return RR_ERR_INVALID;
	}

	EVP_CIPHER_CTX *ctx = aead->dec;
	uint8_t tag_copy[RR_AEAD_TAG_BYTES];
	int n = 0;

	memcpy(tag_copy, tag, sizeof(tag_copy));

	if (EVP_CipherInit_ex2(ctx, NULL, NULL, nonce, 0, NULL) != 1) {
		return RR_ERR_CRYPTO;
	}

	if (aad_len > 0 && EVP_DecryptUpdate(ctx, NULL, &n, aad, (int) aad_len) != 1) {
		return RR_ERR_CRYPTO;
	}

	if (len > 0 && EVP_DecryptUpdate(ctx, out, &n, in, (int) len) != 1) {
		return RR_ERR_CRYPTO;
	}

	if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, RR_AEAD_TAG_BYTES, tag_copy) != 1) {
		return RR_ERR_CRYPTO;
	}

	uint8_t fin[16];

	if (EVP_DecryptFinal_ex(ctx, fin, &n) != 1) {
		return RR_ERR_CORRUPT;
	}

	return RR_OK;
}

rr_status_t rr_aead_open(rr_aead_t *aead, const uint8_t nonce[RR_AEAD_NONCE_BYTES], const void *aad,
                         size_t aad_len, const void *in, size_t len,
                         const uint8_t tag[RR_AEAD_TAG_BYTES], void *out)
{
	rr_status_t st = rr_aead_open_auth(aead, nonce, aad, aad_len, in, len, tag, out);

	return st == RR_ERR_CORRUPT ? RR_ERR_CRYPTO : st;
}
