#ifndef RR_CRYPTO_H
#define RR_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"

#define RR_KEY_BYTES 32u
#define RR_WRAPPED_KEY_BYTES 40u
#define RR_AEAD_NONCE_BYTES 12u
#define RR_AEAD_TAG_BYTES 16u
#define RR_SHA256_BYTES 32u

/* This module is the only caller of OpenSSL in the storage path. */

rr_status_t rr_crypto_random(void *buf, size_t len);

/* Zeroing that the compiler cannot remove. Use it on every key before release. */
void rr_crypto_cleanse(void *buf, size_t len);

/*
 * The KEK file holds exactly RR_KEY_BYTES random bytes. Load fails with RR_ERR_NOT_FOUND when the
 * file is missing, RR_ERR_DENIED when group or other users have any access, and RR_ERR_INVALID
 * when it is not a regular file of the right size. Create makes a new file with mode 0600 and
 * fails when the file exists.
 */
rr_status_t rr_crypto_load_kek(const char *path, uint8_t kek[RR_KEY_BYTES]);
rr_status_t rr_crypto_create_kek(const char *path);

struct rr_file;

/* SHA-256 of the whole file, read from offset 0. */
rr_status_t rr_crypto_sha256_file(const struct rr_file *f, uint8_t out[RR_SHA256_BYTES]);

/* SHA-256 of a buffer. */
rr_status_t rr_crypto_sha256(const void *in, size_t len, uint8_t out[RR_SHA256_BYTES]);

/* AES-256 key wrap (RFC 3394). Unwrap returns RR_ERR_CRYPTO for a wrong key or damaged data. */
rr_status_t rr_crypto_wrap_key(const uint8_t kek[RR_KEY_BYTES], const uint8_t key[RR_KEY_BYTES],
                               uint8_t out[RR_WRAPPED_KEY_BYTES]);
rr_status_t rr_crypto_unwrap_key(const uint8_t kek[RR_KEY_BYTES],
                                 const uint8_t in[RR_WRAPPED_KEY_BYTES], uint8_t key[RR_KEY_BYTES]);

/* AES-256-GCM with one key. One thread uses a handle at a time. */
typedef struct rr_aead rr_aead_t;

rr_status_t rr_aead_create(const uint8_t key[RR_KEY_BYTES], rr_aead_t **out);
void rr_aead_destroy(rr_aead_t *aead);

/* A nonce must never repeat under one key. In and out may be the same buffer. */
rr_status_t rr_aead_seal(rr_aead_t *aead, const uint8_t nonce[RR_AEAD_NONCE_BYTES], const void *aad,
                         size_t aad_len, const void *in, size_t len, void *out,
                         uint8_t tag[RR_AEAD_TAG_BYTES]);

/* Returns RR_ERR_CRYPTO when authentication fails. The output is then undefined. */
rr_status_t rr_aead_open(rr_aead_t *aead, const uint8_t nonce[RR_AEAD_NONCE_BYTES], const void *aad,
                         size_t aad_len, const void *in, size_t len,
                         const uint8_t tag[RR_AEAD_TAG_BYTES], void *out);

#endif
