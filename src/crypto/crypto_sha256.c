/* SPDX-License-Identifier: Apache-2.0 */

#include <openssl/evp.h>

#include "ratchet/crypto/crypto.h"
#include "ratchet/platform/file.h"

#define CHUNK 16384u

rr_status_t rr_crypto_sha256(const void *in, size_t len, uint8_t out[RR_SHA256_BYTES])
{
	unsigned int n = 0;

	if (EVP_Digest(in, len, out, &n, EVP_sha256(), NULL) != 1 || n != RR_SHA256_BYTES) {
		return RR_ERR_CRYPTO;
	}

	return RR_OK;
}

rr_status_t rr_crypto_sha256_file(const rr_file_t *f, uint8_t out[RR_SHA256_BYTES])
{
	uint8_t buf[CHUNK];
	EVP_MD_CTX *ctx = EVP_MD_CTX_new();
	rr_status_t st = RR_OK;
	uint64_t off = 0;
	unsigned int len = 0;

	if (ctx == NULL || EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) != 1) {
		EVP_MD_CTX_free(ctx);

		return RR_ERR_CRYPTO;
	}

	for (;;) {
		size_t n = 0;

		st = rr_file_pread(f, buf, sizeof(buf), off, &n);

		if (st != RR_OK || n == 0) {
			break;
		}

		if (EVP_DigestUpdate(ctx, buf, n) != 1) {
			st = RR_ERR_CRYPTO;
			break;
		}

		off += n;
	}

	if (st == RR_OK && (EVP_DigestFinal_ex(ctx, out, &len) != 1 || len != RR_SHA256_BYTES)) {
		st = RR_ERR_CRYPTO;
	}

	EVP_MD_CTX_free(ctx);

	return st;
}
