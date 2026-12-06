/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/format/crc32c.h"
#include "ratchet/format/extfile_payload.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/extfile.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define BASE "test_extfile.d"
#define DIR_A BASE "/extensions/alpha/global"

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
	static const uint8_t data[6] = {9, 8, 7, 6, 5, 4};
	uint8_t *got = NULL;
	size_t len = 99;
	uint32_t version = 0;

	clean();
	CHECK(rr_extfile_version(BASE, "alpha", "schemas", &version) == RR_OK && version == 0);
	CHECK(rr_extfile_read(BASE, "alpha", "schemas", &version, NULL, &got, &len) ==
	      RR_ERR_NOT_FOUND);

	CHECK(rr_extfile_write(BASE, "alpha", "schemas", 1, NULL, data, sizeof(data)) == RR_OK);
	CHECK(exists(DIR_A "/schemas") && !exists(DIR_A "/.write.tmp"));
	CHECK(rr_extfile_version(BASE, "alpha", "schemas", &version) == RR_OK && version == 1);
	CHECK(rr_extfile_read(BASE, "alpha", "schemas", &version, NULL, &got, &len) == RR_OK);
	CHECK(version == 1 && len == sizeof(data) && memcmp(got, data, len) == 0);
	rr_free(got);

	/* A second write replaces the first, and an empty file is a file. */
	CHECK(rr_extfile_write(BASE, "alpha", "schemas", 2, NULL, NULL, 0) == RR_OK);
	CHECK(rr_extfile_read(BASE, "alpha", "schemas", &version, NULL, &got, &len) == RR_OK);
	CHECK(version == 2 && got == NULL && len == 0);
	CHECK(rr_extfile_version(BASE, "alpha", "schemas", &version) == RR_OK && version == 2);

	/* Another extension and another name are separate files. */
	CHECK(rr_extfile_write(BASE, "alpha", "other", 5, NULL, data, sizeof(data)) == RR_OK);
	CHECK(rr_extfile_write(BASE, "beta", "schemas", 9, NULL, data, sizeof(data)) == RR_OK);
	CHECK(rr_extfile_version(BASE, "alpha", "other", &version) == RR_OK && version == 5);
	CHECK(rr_extfile_version(BASE, "beta", "schemas", &version) == RR_OK && version == 9);
	CHECK(rr_extfile_version(BASE, "alpha", "schemas", &version) == RR_OK && version == 2);
	clean();
	return 0;
}

static int test_refused(void)
{
	static const uint8_t data[1] = {1};
	uint32_t version = 0;
	uint8_t *got = NULL;
	size_t len = 0;

	clean();
	CHECK(rr_extfile_write(BASE, "Bad", "x", 1, NULL, data, 1) == RR_ERR_INVALID);
	CHECK(rr_extfile_write(BASE, "alpha", ".x", 1, NULL, data, 1) == RR_ERR_INVALID);
	CHECK(rr_extfile_write(BASE, "alpha", "../x", 1, NULL, data, 1) == RR_ERR_INVALID);
	CHECK(rr_extfile_write(BASE, "alpha", "x", 0, NULL, data, 1) == RR_ERR_INVALID);
	CHECK(rr_extfile_write(BASE, "alpha", "x", 1, NULL, NULL, 1) == RR_ERR_INVALID);
	CHECK(rr_extfile_write(BASE, "alpha", "x", 1, NULL, data, RR_EXTFILE_MAX_BYTES + 1u) ==
	      RR_ERR_INVALID);
	CHECK(rr_extfile_version(BASE, "alpha", "..", &version) == RR_ERR_INVALID);
	CHECK(rr_extfile_read(BASE, "alpha", ".x", &version, NULL, &got, &len) == RR_ERR_INVALID);
	CHECK(rr_extfile_remove(BASE, "alpha", "a/b") == RR_ERR_INVALID);
	CHECK(!exists(BASE "/extensions"));
	return 0;
}

static int test_damaged(void)
{
	static const uint8_t data[8] = {1, 2, 3, 4, 5, 6, 7, 8};
	uint8_t *got = NULL;
	size_t len = 0;
	uint32_t version = 0;
	rr_file_t f = {.fd = -1};
	uint8_t byte = 0;

	clean();
	CHECK(rr_extfile_write(BASE, "alpha", "x", 3, NULL, data, sizeof(data)) == RR_OK);

	/* A flipped data byte fails the CRC, but the head still gives the version. */
	CHECK(rr_file_open(DIR_A "/x", RR_FILE_READ | RR_FILE_WRITE, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, &byte, 1, 24u + 5u + 1u + 2u) == RR_OK);
	rr_file_close(&f);
	CHECK(rr_extfile_read(BASE, "alpha", "x", &version, NULL, &got, &len) == RR_ERR_CORRUPT);
	CHECK(rr_extfile_version(BASE, "alpha", "x", &version) == RR_OK && version == 3);

	/* A damaged head fails both. */
	CHECK(rr_file_open(DIR_A "/x", RR_FILE_READ | RR_FILE_WRITE, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, &byte, 1, 0) == RR_OK);
	rr_file_close(&f);
	CHECK(rr_extfile_version(BASE, "alpha", "x", &version) == RR_ERR_CORRUPT);
	CHECK(rr_extfile_read(BASE, "alpha", "x", &version, NULL, &got, &len) == RR_ERR_CORRUPT);
	clean();
	return 0;
}

static int g_seen;

static rr_status_t count_name(const char *name, void *ctx)
{
	RR_UNUSED(ctx);
	g_seen += (strcmp(name, "a") == 0) ? 1 : (strcmp(name, "b") == 0) ? 10 : 100;
	return RR_OK;
}

static int test_remove_and_list(void)
{
	static const uint8_t data[1] = {1};

	clean();
	g_seen = 0;
	CHECK(rr_extfile_list(BASE, "alpha", count_name, NULL) == RR_OK && g_seen == 0);
	CHECK(rr_extfile_write(BASE, "alpha", "a", 1, NULL, data, 1) == RR_OK);
	CHECK(rr_extfile_write(BASE, "alpha", "b", 1, NULL, data, 1) == RR_OK);
	CHECK(rr_extfile_list(BASE, "alpha", count_name, NULL) == RR_OK && g_seen == 11);
	CHECK(rr_extfile_list(BASE, "Bad", count_name, NULL) == RR_ERR_INVALID);

	CHECK(rr_extfile_remove(BASE, "alpha", "a") == RR_OK && !exists(DIR_A "/a"));
	CHECK(rr_extfile_remove(BASE, "alpha", "a") == RR_OK);
	CHECK(rr_extfile_remove(BASE, "gamma", "a") == RR_OK);
	g_seen = 0;
	CHECK(rr_extfile_list(BASE, "alpha", count_name, NULL) == RR_OK && g_seen == 10);

	/* A remove leaves a marker: the version goes on, the file is not listed or counted. */
	uint8_t *got = NULL;
	size_t len = 0;
	uint32_t version = 0;
	uint64_t used = 0;

	CHECK(exists(DIR_A "/.tomb-a"));
	CHECK(rr_extfile_version(BASE, "alpha", "a", &version) == RR_OK && version == 2);
	CHECK(rr_extfile_read(BASE, "alpha", "a", &version, NULL, &got, &len) == RR_ERR_NOT_FOUND);
	CHECK(rr_extfile_used(BASE, "alpha", "b", &used) == RR_OK && used == 0);

	/* A second remove changes nothing. */
	CHECK(rr_extfile_remove(BASE, "alpha", "a") == RR_OK);
	CHECK(rr_extfile_version(BASE, "alpha", "a", &version) == RR_OK && version == 2);

	/* A write after the remove goes on from the marker, and the marker goes away. */
	CHECK(rr_extfile_write(BASE, "alpha", "a", 3, NULL, data, 1) == RR_OK);
	CHECK(!exists(DIR_A "/.tomb-a"));
	CHECK(rr_extfile_read(BASE, "alpha", "a", &version, NULL, &got, &len) == RR_OK && version == 3);
	rr_free(got);
	CHECK(rr_extfile_remove(BASE, "alpha", "a") == RR_OK);
	CHECK(rr_extfile_version(BASE, "alpha", "a", &version) == RR_OK && version == 4);
	clean();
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
	uint32_t version = 0;
	uint64_t size = 0;
	rr_file_t f;

	CHECK(rr_crypto_random(kek, sizeof(kek)) == RR_OK);
	CHECK(rr_crypto_random(other, sizeof(other)) == RR_OK);

	CHECK(rr_extfile_write(BASE, "alpha", "x", 3, kek, secret, sizeof(secret)) == RR_OK);
	CHECK(has_pattern(DIR_A "/x", secret, 16) == 0);
	CHECK(rr_extfile_read(BASE, "alpha", "x", &version, kek, &got, &len) == RR_OK &&
	      len == sizeof(secret) && memcmp(got, secret, len) == 0);
	rr_free(got);
	CHECK(rr_extfile_read(BASE, "alpha", "x", &version, other, &got, &len) == RR_ERR_CRYPTO);
	CHECK(rr_extfile_read(BASE, "alpha", "x", &version, NULL, &got, &len) == RR_ERR_INVALID);

	CHECK(rr_file_open(DIR_A "/x", RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_size(&f, &size) == RR_OK);
	rr_file_close(&f);

	/* With the CRC made right again, each byte before the CRC is refused: a head field or the seal.
	 */
	for (size_t off = 0; off < size - 4u; off++) {
		CHECK(patch(DIR_A "/x", off) == 0);
		CHECK(rr_extfile_read(BASE, "alpha", "x", &version, kek, &got, &len) != RR_OK);
		CHECK(patch(DIR_A "/x", off) == 0);
	}

	CHECK(rr_extfile_read(BASE, "alpha", "x", &version, kek, &got, &len) == RR_OK);
	rr_free(got);

	CHECK(rr_extfile_write(BASE, "alpha", "x", 3, kek, NULL, 0) == RR_OK);
	CHECK(rr_extfile_read(BASE, "alpha", "x", &version, kek, &got, &len) == RR_OK && len == 0 &&
	      got == NULL);
	CHECK(rr_extfile_read(BASE, "alpha", "x", &version, other, &got, &len) == RR_ERR_CRYPTO);
	CHECK(rr_extfile_write(BASE, "alpha", "x", 3, NULL, secret, sizeof(secret)) == RR_OK);
	CHECK(rr_extfile_read(BASE, "alpha", "x", &version, kek, &got, &len) == RR_ERR_INVALID);
	CHECK(rr_extfile_read(BASE, "alpha", "x", &version, NULL, &got, &len) == RR_OK &&
	      len == sizeof(secret));
	rr_free(got);
	CHECK(has_pattern(DIR_A "/x", secret, 16) == 1);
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
	uint32_t version = 0;
	bool sealed = true;
	rr_file_t f;

	CHECK(rr_crypto_random(kek, sizeof(kek)) == RR_OK);
	CHECK(rr_crypto_random(other, sizeof(other)) == RR_OK);

	CHECK(rr_extfile_wrapped_key(DIR_A "/w", wrapped, &sealed) == RR_ERR_NOT_FOUND);
	CHECK(rr_extfile_write(BASE, "alpha", "w", 1, kek, (const uint8_t *) "abcdefgh", 8) == RR_OK);
	CHECK(rr_extfile_wrapped_key(DIR_A "/w", wrapped, &sealed) == RR_OK && sealed);
	CHECK(rr_crypto_unwrap_key(kek, wrapped, key) == RR_OK);
	CHECK(rr_crypto_unwrap_key(other, wrapped, key) != RR_OK);

	/* The key wrapped again under another KEK: only that KEK opens the file, and the data is the
	 * same. */
	CHECK(rr_extfile_wrapped_key(DIR_A "/w", wrapped, &sealed) == RR_OK && sealed);
	CHECK(rr_crypto_unwrap_key(kek, wrapped, key) == RR_OK);
	CHECK(rr_crypto_wrap_key(other, key, wrapped) == RR_OK);
	CHECK(rr_extfile_set_wrapped_key(DIR_A "/w", wrapped) == RR_OK);
	CHECK(rr_extfile_read(BASE, "alpha", "w", &version, other, &got, &len) == RR_OK && len == 8 &&
	      memcmp(got, "abcdefgh", 8) == 0);
	rr_free(got);
	CHECK(rr_extfile_read(BASE, "alpha", "w", &version, kek, &got, &len) == RR_ERR_CRYPTO);
	CHECK(rr_extfile_set_wrapped_key(DIR_A "/none", wrapped) == RR_ERR_NOT_FOUND);

	CHECK(rr_extfile_write(BASE, "alpha", "w", 2, NULL, (const uint8_t *) "abcdefgh", 8) == RR_OK);
	CHECK(rr_extfile_wrapped_key(DIR_A "/w", wrapped, &sealed) == RR_OK && !sealed);
	CHECK(rr_extfile_set_wrapped_key(DIR_A "/w", wrapped) == RR_ERR_INVALID);

	/* A marker has no data and is never sealed. */
	CHECK(rr_extfile_remove(BASE, "alpha", "w") == RR_OK);
	CHECK(rr_extfile_wrapped_key(DIR_A "/.tomb-w", wrapped, &sealed) == RR_OK && !sealed);

	/* A file that is too short, and a head that is wrong. */
	CHECK(rr_file_open(BASE "/short.ext", RR_FILE_WRITE | RR_FILE_CREATE, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, "RRXF", 4, 0) == RR_OK);
	rr_file_close(&f);
	CHECK(rr_extfile_wrapped_key(BASE "/short.ext", wrapped, &sealed) == RR_ERR_CORRUPT);
	CHECK(rr_extfile_write(BASE, "alpha", "w", 3, kek, (const uint8_t *) "abcdefgh", 8) == RR_OK);
	CHECK(patch(DIR_A "/w", 0) == 0);
	CHECK(rr_extfile_wrapped_key(DIR_A "/w", wrapped, &sealed) == RR_ERR_CORRUPT);
	CHECK(patch(DIR_A "/w", 0) == 0);
	CHECK(rr_extfile_wrapped_key(DIR_A "/w", wrapped, &sealed) == RR_OK && sealed);
	return 0;
}

int main(void)
{
	if (test_write_read() != 0 || test_refused() != 0 || test_damaged() != 0 ||
	    test_remove_and_list() != 0 || test_sealed() != 0 || test_wrapped_key() != 0) {
		return 1;
	}

	puts("extfile: ok");
	return 0;
}
