/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/format/crc32c.h"
#include "ratchet/format/ext_payload.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/extblob.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define BASE "test_extblob.d"
#define FILE_A BASE "/extensions/alpha/topics/7/state.ext"

static rr_status_t rm_visit(const char *name, void *ctx)
{
	char path[512];

	snprintf(path, sizeof(path), "%s/%s", (const char *) ctx, name);

	if (rr_file_unlink(path) != RR_OK) {
		rr_dir_list(path, rm_visit, path);
		rr_dir_remove(path);
	}

	return RR_OK;
}

static void clean(void)
{
	if (rr_dir_list(BASE, rm_visit, BASE) == RR_OK) {
		rr_dir_remove(BASE);
	}
}

static int exists(const char *path)
{
	rr_file_t f;

	if (rr_file_open(path, RR_FILE_READ, &f) != RR_OK) {
		return 0;
	}

	rr_file_close(&f);
	return 1;
}

static int test_write_read(void)
{
	static const uint8_t blob[6] = {9, 8, 7, 6, 5, 4};
	uint8_t *got = NULL;
	size_t len = 99;

	clean();
	CHECK(rr_dir_create(BASE) == RR_OK);
	CHECK(rr_extblob_read(BASE, 7, "alpha", NULL, &got, &len) == RR_ERR_NOT_FOUND);
	CHECK(rr_extblob_write(BASE, 7, "alpha", NULL, blob, sizeof(blob)) == RR_OK);
	CHECK(exists(FILE_A));
	CHECK(rr_extblob_read(BASE, 7, "alpha", NULL, &got, &len) == RR_OK);
	CHECK(len == sizeof(blob) && memcmp(got, blob, len) == 0);
	rr_free(got);

	/* A second write replaces the first, an empty blob is stored and read back as empty. */
	CHECK(rr_extblob_write(BASE, 7, "alpha", NULL, blob, 2) == RR_OK);
	CHECK(rr_extblob_read(BASE, 7, "alpha", NULL, &got, &len) == RR_OK && len == 2 && got[1] == 8);
	rr_free(got);
	CHECK(rr_extblob_write(BASE, 7, "alpha", NULL, NULL, 0) == RR_OK);
	CHECK(rr_extblob_read(BASE, 7, "alpha", NULL, &got, &len) == RR_OK && len == 0 && got == NULL);

	/* The two keys are independent: another topic, another extension. */
	CHECK(rr_extblob_write(BASE, 8, "alpha", NULL, blob, 3) == RR_OK);
	CHECK(rr_extblob_write(BASE, 7, "beta", NULL, blob, 4) == RR_OK);
	CHECK(rr_extblob_read(BASE, 8, "alpha", NULL, &got, &len) == RR_OK && len == 3);
	rr_free(got);
	CHECK(rr_extblob_read(BASE, 7, "beta", NULL, &got, &len) == RR_OK && len == 4);
	rr_free(got);
	return 0;
}

static int test_refusals(void)
{
	static const uint8_t blob[1] = {1};
	static uint8_t big[RR_EXT_BLOB_MAX_BYTES + 1u];
	uint8_t *got = NULL;
	size_t len = 0;

	CHECK(rr_extblob_write(BASE, 0, "alpha", NULL, blob, 1) == RR_ERR_INVALID);
	CHECK(rr_extblob_write(BASE, 7, "Alpha", NULL, blob, 1) == RR_ERR_INVALID);
	CHECK(rr_extblob_write(BASE, 7, "../x", NULL, blob, 1) == RR_ERR_INVALID);
	CHECK(rr_extblob_write(BASE, 7, "alpha", NULL, NULL, 1) == RR_ERR_INVALID);
	CHECK(rr_extblob_write(BASE, 7, "alpha", NULL, big, sizeof(big)) == RR_ERR_INVALID);
	CHECK(rr_extblob_read(BASE, 7, "a/b", NULL, &got, &len) == RR_ERR_INVALID);
	CHECK(rr_extblob_remove(BASE, 7, "a b") == RR_ERR_INVALID);
	return 0;
}

/* A flipped byte, a cut and a file of another topic are refused. */
static int test_damage(void)
{
	static const uint8_t blob[8] = {1, 2, 3, 4, 5, 6, 7, 8};
	uint8_t *got = NULL;
	size_t len = 0;
	rr_file_t f;
	uint64_t size = 0;

	CHECK(rr_extblob_write(BASE, 7, "alpha", NULL, blob, sizeof(blob)) == RR_OK);
	CHECK(rr_file_open(FILE_A, RR_FILE_READ | RR_FILE_WRITE, &f) == RR_OK);
	CHECK(rr_file_size(&f, &size) == RR_OK);

	for (uint64_t off = 0; off < size; off++) {
		uint8_t b = 0;
		size_t n = 0;

		CHECK(rr_file_pread(&f, &b, 1, off, &n) == RR_OK && n == 1);
		b ^= 0x40;
		CHECK(rr_file_pwrite(&f, &b, 1, off) == RR_OK);
		CHECK(rr_extblob_read(BASE, 7, "alpha", NULL, &got, &len) == RR_ERR_CORRUPT);
		b ^= 0x40;
		CHECK(rr_file_pwrite(&f, &b, 1, off) == RR_OK);
	}

	CHECK(rr_extblob_read(BASE, 7, "alpha", NULL, &got, &len) == RR_OK);
	rr_free(got);

	CHECK(rr_file_truncate(&f, size - 1) == RR_OK);
	CHECK(rr_extblob_read(BASE, 7, "alpha", NULL, &got, &len) == RR_ERR_CORRUPT);
	rr_file_close(&f);
	return 0;
}

static int test_remove(void)
{
	static const uint8_t blob[1] = {1};
	uint8_t *got = NULL;
	size_t len = 0;

	clean();
	CHECK(rr_dir_create(BASE) == RR_OK);
	CHECK(rr_extblob_write(BASE, 7, "alpha", NULL, blob, 1) == RR_OK);
	CHECK(rr_extblob_write(BASE, 7, "beta", NULL, blob, 1) == RR_OK);
	CHECK(rr_extblob_write(BASE, 8, "alpha", NULL, blob, 1) == RR_OK);

	/* A file that is not there is not an error, and the empty folder goes. */
	CHECK(rr_extblob_remove(BASE, 7, "alpha") == RR_OK);
	CHECK(rr_extblob_remove(BASE, 7, "alpha") == RR_OK);
	CHECK(!exists(FILE_A));
	CHECK(rr_extblob_read(BASE, 8, "alpha", NULL, &got, &len) == RR_OK);
	rr_free(got);

	/* remove_topic goes through every extension. */
	CHECK(rr_extblob_remove_topic(BASE, 7) == RR_OK);
	CHECK(rr_extblob_read(BASE, 7, "beta", NULL, &got, &len) == RR_ERR_NOT_FOUND);
	CHECK(rr_extblob_read(BASE, 8, "alpha", NULL, &got, &len) == RR_OK);
	rr_free(got);
	CHECK(rr_extblob_remove_topic(BASE, 8) == RR_OK);
	CHECK(rr_extblob_remove_topic(BASE, 8) == RR_OK);
	CHECK(rr_extblob_read(BASE, 8, "alpha", NULL, &got, &len) == RR_ERR_NOT_FOUND);
	CHECK(rr_extblob_remove_topic("test_extblob_none.d", 1) == RR_OK);
	return 0;
}

/* Flip one byte of the file and make the CRC match again, so that only the seal can refuse it. */
static int patch(const char *path, size_t off)
{
	static uint8_t buf[8192];
	rr_file_t f;
	uint64_t size = 0;
	size_t n = 0;

	CHECK(rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE, &f) == RR_OK);
	CHECK(rr_file_size(&f, &size) == RR_OK && size <= sizeof(buf) && off < size - 4u);
	CHECK(rr_file_pread(&f, buf, (size_t) size, 0, &n) == RR_OK && n == size);
	buf[off] ^= 0x01;
	rr_put_le32(buf + size - 4u, rr_crc32c(buf, (size_t) size - 4u));
	CHECK(rr_file_pwrite(&f, buf, (size_t) size, 0) == RR_OK);
	rr_file_close(&f);
	return 0;
}

static int has_pattern(const char *path, const uint8_t *pat, size_t pat_len)
{
	static uint8_t buf[8192];
	rr_file_t f;
	uint64_t size = 0;
	size_t n = 0;
	int found = 0;

	if (rr_file_open(path, RR_FILE_READ, &f) != RR_OK) {
		return -1;
	}

	if (rr_file_size(&f, &size) == RR_OK && size <= sizeof(buf) &&
	    rr_file_pread(&f, buf, (size_t) size, 0, &n) == RR_OK) {
		for (size_t i = 0; i + pat_len <= n; i++) {
			found = found || memcmp(buf + i, pat, pat_len) == 0;
		}
	}

	rr_file_close(&f);
	return found;
}

static int test_sealed(void)
{
	static const uint8_t secret[24] = "secret-secret-secret-0K";
	uint8_t kek[RR_KEY_BYTES];
	uint8_t other[RR_KEY_BYTES];
	uint8_t *got = NULL;
	size_t len = 0;
	uint64_t size = 0;
	rr_file_t f;

	CHECK(rr_crypto_random(kek, sizeof(kek)) == RR_OK);
	CHECK(rr_crypto_random(other, sizeof(other)) == RR_OK);

	CHECK(rr_extblob_write(BASE, 7, "alpha", kek, secret, sizeof(secret)) == RR_OK);
	CHECK(has_pattern(FILE_A, secret, 16) == 0);
	CHECK(rr_extblob_read(BASE, 7, "alpha", kek, &got, &len) == RR_OK && len == sizeof(secret) &&
	      memcmp(got, secret, len) == 0);
	rr_free(got);
	CHECK(rr_extblob_read(BASE, 7, "alpha", other, &got, &len) == RR_ERR_CRYPTO);
	CHECK(rr_extblob_read(BASE, 7, "alpha", NULL, &got, &len) == RR_ERR_INVALID);

	CHECK(rr_file_open(FILE_A, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_size(&f, &size) == RR_OK);
	rr_file_close(&f);

	/* With the CRC made right again, each byte before the CRC is refused: a head field or the seal.
	 */
	for (size_t off = 0; off < size - 4u; off++) {
		CHECK(patch(FILE_A, off) == 0);
		CHECK(rr_extblob_read(BASE, 7, "alpha", kek, &got, &len) != RR_OK);
		CHECK(patch(FILE_A, off) == 0);
	}

	CHECK(rr_extblob_read(BASE, 7, "alpha", kek, &got, &len) == RR_OK);
	rr_free(got);

	CHECK(rr_extblob_write(BASE, 7, "alpha", kek, NULL, 0) == RR_OK);
	CHECK(rr_extblob_read(BASE, 7, "alpha", kek, &got, &len) == RR_OK && len == 0 && got == NULL);
	CHECK(rr_extblob_read(BASE, 7, "alpha", other, &got, &len) == RR_ERR_CRYPTO);
	CHECK(rr_extblob_write(BASE, 7, "alpha", NULL, secret, sizeof(secret)) == RR_OK);
	CHECK(rr_extblob_read(BASE, 7, "alpha", kek, &got, &len) == RR_ERR_INVALID);
	CHECK(rr_extblob_read(BASE, 7, "alpha", NULL, &got, &len) == RR_OK && len == sizeof(secret));
	rr_free(got);
	CHECK(has_pattern(FILE_A, secret, 16) == 1);
	return 0;
}

/* The wrapped key at the start of the sealed data opens with the KEK that sealed the file. */
static int test_wrapped_key(void)
{
	uint8_t kek[RR_KEY_BYTES];
	uint8_t other[RR_KEY_BYTES];
	uint8_t wrapped[RR_WRAPPED_KEY_BYTES];
	uint8_t key[RR_KEY_BYTES];
	uint8_t *got = NULL;
	size_t len = 0;
	bool sealed = true;
	rr_file_t f;

	CHECK(rr_crypto_random(kek, sizeof(kek)) == RR_OK);
	CHECK(rr_crypto_random(other, sizeof(other)) == RR_OK);

	CHECK(rr_extblob_remove(BASE, 7, "alpha") == RR_OK);
	CHECK(rr_extblob_wrapped_key(FILE_A, wrapped, &sealed) == RR_ERR_NOT_FOUND);
	CHECK(rr_extblob_write(BASE, 7, "alpha", kek, (const uint8_t *) "abcdefgh", 8) == RR_OK);
	CHECK(rr_extblob_wrapped_key(FILE_A, wrapped, &sealed) == RR_OK && sealed);
	CHECK(rr_crypto_unwrap_key(kek, wrapped, key) == RR_OK);
	CHECK(rr_crypto_unwrap_key(other, wrapped, key) != RR_OK);

	/* The key wrapped again under another KEK: only that KEK opens the file, and the data is the
	 * same. */
	CHECK(rr_extblob_wrapped_key(FILE_A, wrapped, &sealed) == RR_OK && sealed);
	CHECK(rr_crypto_unwrap_key(kek, wrapped, key) == RR_OK);
	CHECK(rr_crypto_wrap_key(other, key, wrapped) == RR_OK);
	CHECK(rr_extblob_set_wrapped_key(FILE_A, wrapped) == RR_OK);
	CHECK(rr_extblob_read(BASE, 7, "alpha", other, &got, &len) == RR_OK && len == 8 &&
	      memcmp(got, "abcdefgh", 8) == 0);
	rr_free(got);
	CHECK(rr_extblob_read(BASE, 7, "alpha", kek, &got, &len) == RR_ERR_CRYPTO);
	CHECK(rr_extblob_set_wrapped_key(BASE "/none.ext", wrapped) == RR_ERR_NOT_FOUND);

	CHECK(rr_extblob_write(BASE, 7, "alpha", NULL, (const uint8_t *) "abcdefgh", 8) == RR_OK);
	CHECK(rr_extblob_wrapped_key(FILE_A, wrapped, &sealed) == RR_OK && !sealed);
	CHECK(rr_extblob_set_wrapped_key(FILE_A, wrapped) == RR_ERR_INVALID);

	/* A file that is too short, and a head that is wrong. */
	CHECK(rr_file_open(BASE "/short.ext", RR_FILE_WRITE | RR_FILE_CREATE, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, "RREX", 4, 0) == RR_OK);
	rr_file_close(&f);
	CHECK(rr_extblob_wrapped_key(BASE "/short.ext", wrapped, &sealed) == RR_ERR_CORRUPT);
	CHECK(rr_extblob_write(BASE, 7, "alpha", kek, (const uint8_t *) "abcdefgh", 8) == RR_OK);
	CHECK(patch(FILE_A, 0) == 0);
	CHECK(rr_extblob_wrapped_key(FILE_A, wrapped, &sealed) == RR_ERR_CORRUPT);
	CHECK(patch(FILE_A, 0) == 0);
	CHECK(rr_extblob_wrapped_key(FILE_A, wrapped, &sealed) == RR_OK && sealed);
	return 0;
}

int main(void)
{
	if (test_write_read() != 0 || test_refusals() != 0 || test_damage() != 0 ||
	    test_remove() != 0 || test_sealed() != 0 || test_wrapped_key() != 0) {
		clean();
		return 1;
	}

	clean();

	rr_mem_stats_t s;

	rr_mem_get_total_stats(&s);

	if (s.used_bytes != 0) {
		fprintf(stderr, "FAIL leak %llu bytes\n", (unsigned long long) s.used_bytes);
		return 1;
	}

	puts("extblob: ok");
	return 0;
}
