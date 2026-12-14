/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "ratchet/core/limits.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/crypto/node_id.h"
#include "ratchet/platform/file.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static int hexval(char c)
{
	return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
}

static size_t unhex(const char *hex, uint8_t *out)
{
	size_t n = strlen(hex) / 2;

	for (size_t i = 0; i < n; i++) {
		out[i] = (uint8_t) (hexval(hex[2 * i]) * 16 + hexval(hex[2 * i + 1]));
	}

	return n;
}

static int test_random(void)
{
	uint8_t a[32] = {0};
	uint8_t b[32] = {0};

	CHECK(rr_crypto_random(a, sizeof(a)) == RR_OK);
	CHECK(rr_crypto_random(b, sizeof(b)) == RR_OK);
	CHECK(memcmp(a, b, sizeof(a)) != 0);
	CHECK(rr_crypto_random(a, 0) == RR_OK);

	rr_crypto_cleanse(a, sizeof(a));

	for (size_t i = 0; i < sizeof(a); i++) {
		CHECK(a[i] == 0);
	}

	return 0;
}

static int test_wrap(void)
{
	/* RFC 3394 section 4.6: 256-bit data with a 256-bit KEK. */
	uint8_t kek[32];
	uint8_t key[32];
	uint8_t expect[40];
	uint8_t out[40];
	uint8_t back[32];

	unhex("000102030405060708090A0B0C0D0E0F101112131415161718191A1B1C1D1E1F", kek);
	unhex("00112233445566778899AABBCCDDEEFF000102030405060708090A0B0C0D0E0F", key);
	unhex("28C9F404C4B810F4CBCCB35CFB87F8263F5786E2D80ED326CBC7F0E71A99F43BFB988B9B7A02DD21",
	      expect);

	CHECK(rr_crypto_wrap_key(kek, key, out) == RR_OK);
	CHECK(memcmp(out, expect, sizeof(out)) == 0);
	CHECK(rr_crypto_unwrap_key(kek, out, back) == RR_OK);
	CHECK(memcmp(back, key, sizeof(key)) == 0);

	uint8_t wrong[32];

	memcpy(wrong, kek, sizeof(wrong));
	wrong[0] ^= 1;
	CHECK(rr_crypto_unwrap_key(wrong, out, back) == RR_ERR_CRYPTO);

	for (size_t i = 0; i < sizeof(out); i++) {
		uint8_t bad[40];

		memcpy(bad, out, sizeof(bad));
		bad[i] ^= 0x80;
		CHECK(rr_crypto_unwrap_key(kek, bad, back) == RR_ERR_CRYPTO);
	}

	return 0;
}

static int test_gcm_vector(void)
{
	/* McGrew and Viega GCM test case 14: zero key, zero nonce, 16 zero bytes. */
	uint8_t key[32] = {0};
	uint8_t nonce[12] = {0};
	uint8_t pt[16] = {0};
	uint8_t ct[16];
	uint8_t tag[16];
	uint8_t want_ct[16];
	uint8_t want_tag[16];
	rr_aead_t *a;

	unhex("cea7403d4d606b6e074ec5d3baf39d18", want_ct);
	unhex("d0d1c8a799996bf0265b98b5d48ab919", want_tag);
	CHECK(rr_aead_create(key, &a) == RR_OK);
	CHECK(rr_aead_seal(a, nonce, NULL, 0, pt, sizeof(pt), ct, tag) == RR_OK);
	CHECK(memcmp(ct, want_ct, sizeof(ct)) == 0);
	CHECK(memcmp(tag, want_tag, sizeof(tag)) == 0);
	rr_aead_destroy(a);
	return 0;
}

static int test_aead(void)
{
	uint8_t key[32];
	uint8_t nonce[12];
	uint8_t aad[40];
	uint8_t pt[300];
	uint8_t buf[300];
	uint8_t tag[16];
	uint8_t out[300];
	rr_aead_t *a;

	CHECK(rr_crypto_random(key, sizeof(key)) == RR_OK);
	CHECK(rr_crypto_random(nonce, sizeof(nonce)) == RR_OK);
	CHECK(rr_crypto_random(aad, sizeof(aad)) == RR_OK);
	CHECK(rr_crypto_random(pt, sizeof(pt)) == RR_OK);
	CHECK(rr_aead_create(key, &a) == RR_OK);

	memcpy(buf, pt, sizeof(pt));
	CHECK(rr_aead_seal(a, nonce, aad, sizeof(aad), buf, sizeof(buf), buf, tag) == RR_OK);
	CHECK(memcmp(buf, pt, sizeof(pt)) != 0);
	CHECK(rr_aead_open(a, nonce, aad, sizeof(aad), buf, sizeof(buf), tag, out) == RR_OK);
	CHECK(memcmp(out, pt, sizeof(pt)) == 0);

	uint8_t bad_tag[16];
	uint8_t bad_ct[300];
	uint8_t bad_aad[40];
	uint8_t bad_nonce[12];

	memcpy(bad_tag, tag, sizeof(tag));
	bad_tag[3] ^= 1;
	CHECK(rr_aead_open(a, nonce, aad, sizeof(aad), buf, sizeof(buf), bad_tag, out) ==
	      RR_ERR_CRYPTO);

	memcpy(bad_ct, buf, sizeof(buf));
	bad_ct[299] ^= 1;
	CHECK(rr_aead_open(a, nonce, aad, sizeof(aad), bad_ct, sizeof(bad_ct), tag, out) ==
	      RR_ERR_CRYPTO);

	memcpy(bad_aad, aad, sizeof(aad));
	bad_aad[0] ^= 1;
	CHECK(rr_aead_open(a, nonce, bad_aad, sizeof(bad_aad), buf, sizeof(buf), tag, out) ==
	      RR_ERR_CRYPTO);

	memcpy(bad_nonce, nonce, sizeof(nonce));
	bad_nonce[11] ^= 1;
	CHECK(rr_aead_open(a, bad_nonce, aad, sizeof(aad), buf, sizeof(buf), tag, out) ==
	      RR_ERR_CRYPTO);

	CHECK(rr_aead_open(a, nonce, aad, sizeof(aad), buf, sizeof(buf), tag, out) == RR_OK);

	uint8_t other[32];
	rr_aead_t *b;

	memcpy(other, key, sizeof(other));
	other[0] ^= 1;
	CHECK(rr_aead_create(other, &b) == RR_OK);
	CHECK(rr_aead_open(b, nonce, aad, sizeof(aad), buf, sizeof(buf), tag, out) == RR_ERR_CRYPTO);
	CHECK(rr_aead_open_auth(b, nonce, aad, sizeof(aad), buf, sizeof(buf), tag, out) ==
	      RR_ERR_CORRUPT);
	rr_aead_destroy(b);

	CHECK(rr_aead_open_auth(a, nonce, aad, sizeof(aad), buf, sizeof(buf), bad_tag, out) ==
	      RR_ERR_CORRUPT);
	CHECK(rr_aead_open_auth(a, nonce, aad, sizeof(aad), bad_ct, sizeof(bad_ct), tag, out) ==
	      RR_ERR_CORRUPT);
	CHECK(rr_aead_open_auth(a, nonce, bad_aad, sizeof(bad_aad), buf, sizeof(buf), tag, out) ==
	      RR_ERR_CORRUPT);
	CHECK(rr_aead_open_auth(a, bad_nonce, aad, sizeof(aad), buf, sizeof(buf), tag, out) ==
	      RR_ERR_CORRUPT);
	CHECK(rr_aead_open_auth(a, nonce, aad, sizeof(aad), buf, sizeof(buf), tag, out) == RR_OK);
	CHECK(memcmp(out, pt, sizeof(pt)) == 0);

	rr_aead_destroy(a);
	return 0;
}

#define KEK_PATH "test_kek.tmp"

static int write_file(const void *bytes, size_t len)
{
	rr_file_t f;

	rr_file_unlink(KEK_PATH);
	CHECK(rr_file_open(KEK_PATH, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, bytes, len, 0) == RR_OK);
	rr_file_close(&f);
	return 0;
}

static int test_kek(void)
{
	uint8_t a[32];
	uint8_t b[32];
	uint8_t zero[32] = {0};
	uint8_t data[40] = {1};
	rr_file_info_t info;
	rr_file_t f;

	rr_file_unlink(KEK_PATH);
	CHECK(rr_crypto_load_kek(KEK_PATH, a) == RR_ERR_NOT_FOUND);
	CHECK(rr_crypto_create_kek(KEK_PATH) == RR_OK);
	CHECK(rr_crypto_create_kek(KEK_PATH) == RR_ERR_IO);

	CHECK(rr_file_open(KEK_PATH, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_info(&f, &info) == RR_OK);
	rr_file_close(&f);
	CHECK(info.regular && info.size == 32 && info.mode == 0600);

	CHECK(rr_crypto_load_kek(KEK_PATH, a) == RR_OK);
	CHECK(rr_crypto_load_kek(KEK_PATH, b) == RR_OK);
	CHECK(memcmp(a, b, sizeof(a)) == 0 && memcmp(a, zero, sizeof(a)) != 0);

	/* Any access for group or other users is refused, even read only. */
	CHECK(chmod(KEK_PATH, 0640) == 0);
	CHECK(rr_crypto_load_kek(KEK_PATH, a) == RR_ERR_DENIED);
	CHECK(chmod(KEK_PATH, 0604) == 0);
	CHECK(rr_crypto_load_kek(KEK_PATH, a) == RR_ERR_DENIED);
	CHECK(chmod(KEK_PATH, 0400) == 0);
	CHECK(rr_crypto_load_kek(KEK_PATH, a) == RR_OK);
	CHECK(chmod(KEK_PATH, 0600) == 0);

	CHECK(write_file(data, 31) == 0 && rr_crypto_load_kek(KEK_PATH, a) == RR_ERR_INVALID);
	CHECK(write_file(data, 33) == 0 && rr_crypto_load_kek(KEK_PATH, a) == RR_ERR_INVALID);
	CHECK(write_file(data, 0) == 0 && rr_crypto_load_kek(KEK_PATH, a) == RR_ERR_INVALID);
	CHECK(write_file(data, 32) == 0 && rr_crypto_load_kek(KEK_PATH, a) == RR_OK);
	CHECK(a[0] == 1);
	CHECK(rr_crypto_load_kek(".", a) == RR_ERR_INVALID);
	CHECK(rr_file_unlink(KEK_PATH) == RR_OK);
	return 0;
}

static int test_seal(void)
{
	static const size_t sizes[] = {0, 1, 15, 16, 100, 70000};
	uint8_t kek[RR_KEY_BYTES];
	uint8_t other[RR_KEY_BYTES];
	static uint8_t plain[70000];
	static uint8_t sealed[70000 + RR_SEALED_OVERHEAD];
	static uint8_t again[70000 + RR_SEALED_OVERHEAD];
	static uint8_t back[70000];
	const char aad[] = "ext/name";

	CHECK(rr_crypto_random(kek, sizeof(kek)) == RR_OK);
	CHECK(rr_crypto_random(other, sizeof(other)) == RR_OK);
	CHECK(rr_crypto_random(plain, sizeof(plain)) == RR_OK);

	for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		size_t n = sizes[i];
		size_t total = n + RR_SEALED_OVERHEAD;

		CHECK(rr_crypto_seal(kek, aad, sizeof(aad), plain, n, sealed) == RR_OK);
		CHECK(rr_crypto_seal(kek, aad, sizeof(aad), plain, n, again) == RR_OK);
		CHECK(memcmp(sealed, again, total) != 0);

		memset(back, 0xAA, sizeof(back));
		CHECK(rr_crypto_unseal(kek, aad, sizeof(aad), sealed, total, back) == RR_OK);
		CHECK(n == 0 || memcmp(back, plain, n) == 0);

		CHECK(rr_crypto_unseal(other, aad, sizeof(aad), sealed, total, back) == RR_ERR_CRYPTO);
		CHECK(rr_crypto_unseal(kek, "ext/nam", 8, sealed, total, back) == RR_ERR_CRYPTO);
		CHECK(rr_crypto_unseal(kek, NULL, 0, sealed, total, back) == RR_ERR_CRYPTO);
		CHECK(rr_crypto_unseal(kek, aad, sizeof(aad), sealed, total - 1, back) ==
		      (n == 0 ? RR_ERR_CORRUPT : RR_ERR_CRYPTO));

		size_t spots[] = {0, RR_WRAPPED_KEY_BYTES - 1, RR_WRAPPED_KEY_BYTES,
		                  RR_WRAPPED_KEY_BYTES + RR_AEAD_NONCE_BYTES, total - 1};

		for (size_t k = 0; k < sizeof(spots) / sizeof(spots[0]); k++) {
			sealed[spots[k]] ^= 0x01;
			memset(back, 0xAA, sizeof(back));
			CHECK(rr_crypto_unseal(kek, aad, sizeof(aad), sealed, total, back) == RR_ERR_CRYPTO);
			CHECK(n == 0 || back[0] == 0);
			sealed[spots[k]] ^= 0x01;
		}

		CHECK(rr_crypto_unseal(kek, aad, sizeof(aad), sealed, total, back) == RR_OK);
	}

	CHECK(rr_crypto_unseal(kek, aad, sizeof(aad), sealed, RR_SEALED_OVERHEAD - 1, back) ==
	      RR_ERR_CORRUPT);
	CHECK(rr_crypto_unseal(kek, aad, sizeof(aad), sealed, 0, back) == RR_ERR_CORRUPT);
	return 0;
}

static int test_node_id(void)
{
	int32_t id = 0;

	/* Vectors from an independent SHA-256 (python hashlib). */
	CHECK(rr_crypto_node_id("localhost", 7443, &id) == RR_OK && id == 1819152922);
	CHECK(rr_crypto_node_id("127.0.0.1", 7443, &id) == RR_OK && id == 1267502340);
	CHECK(rr_crypto_node_id("::1", 9000, &id) == RR_OK && id == 731931482);
	CHECK(rr_crypto_node_id("db2.internal", 7443, &id) == RR_OK && id == 353345321);
	CHECK(rr_crypto_node_id("a", 1, &id) == RR_OK && id == 641739819);

	/* The text is compared as written: no case folding, and the port is part of it. */
	int32_t other = 0;

	CHECK(rr_crypto_node_id("Localhost", 7443, &other) == RR_OK && other != 1819152922);
	CHECK(rr_crypto_node_id("localhost", 7444, &other) == RR_OK && other != 1819152922);

	char longest[RR_NODE_HOST_MAX + 1];

	memset(longest, 'h', RR_NODE_HOST_MAX);
	longest[RR_NODE_HOST_MAX] = '\0';
	CHECK(rr_crypto_node_id(longest, 80, &id) == RR_OK && id > 0);
	CHECK(rr_crypto_node_id("", 80, &id) == RR_ERR_INVALID);
	CHECK(rr_crypto_node_id(NULL, 80, &id) == RR_ERR_INVALID);
	CHECK(rr_crypto_node_id("h", 0, &id) == RR_ERR_INVALID);
	char too_long[RR_NODE_HOST_MAX + 2];

	memset(too_long, 'h', RR_NODE_HOST_MAX + 1);
	too_long[RR_NODE_HOST_MAX + 1] = '\0';
	CHECK(rr_crypto_node_id(too_long, 80, &id) == RR_ERR_INVALID);

	/* Every id is in range, over a spread of addresses. */
	for (unsigned p = 1; p < 3000; p++) {
		CHECK(rr_crypto_node_id("node.example", (uint16_t) p, &id) == RR_OK && id >= 1);
	}

	return 0;
}

int main(void)
{
	if (test_random() != 0 || test_wrap() != 0 || test_gcm_vector() != 0 || test_aead() != 0 ||
	    test_kek() != 0 || test_seal() != 0 || test_node_id() != 0) {
		return 1;
	}

	puts("crypto: ok");
	return 0;
}
