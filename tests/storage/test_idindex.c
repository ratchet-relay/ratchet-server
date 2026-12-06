/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/idindex.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR_NAME "testdata/idindex"
#define PATH DIR_NAME "/a.idx"

static const uint8_t kek[RR_KEY_BYTES] = {1, 2, 3, 4, 5, 6, 7, 8};
static const uint8_t other_kek[RR_KEY_BYTES] = {9, 9, 9};

static void make_id(uint8_t *id, uint64_t n)
{
	/* A spread of bytes, so the order of the ids is not the order of n. */
	uint64_t x = n * 0x9e3779b97f4a7c15ull + 12345u;

	for (size_t i = 0; i < RR_IDEM_KEY_BYTES; i += 8) {
		x ^= x >> 31;
		x *= 0xff51afd7ed558ccdull;
		rr_put_le64(id + i, x);
	}
}

static void clean(void)
{
	(void) rr_file_unlink(PATH);
	(void) rr_file_unlink(PATH ".tmp");
	(void) rr_dir_remove(DIR_NAME);
}

static int fresh(void)
{
	clean();
	CHECK(rr_dir_create_all(DIR_NAME) == RR_OK);
	return 0;
}

static rr_status_t build(size_t n, const uint8_t *key, uint64_t seq_base)
{
	static rr_idindex_entry_t e[20000];
	rr_idindex_config_t cfg = {.path = PATH,
	                           .group_id = 1,
	                           .topic_id = 7,
	                           .partition = 3,
	                           .base_offset = 4096,
	                           .kek = key};

	for (size_t i = 0; i < n; i++) {
		make_id(e[i].id, i);
		e[i].seq = seq_base + i;
	}

	return rr_idindex_write(&cfg, e, n);
}

/* Every id is found with its sequence, and ids that were never added are not. */
static int check_all(rr_idindex_t *ix, size_t n, uint64_t seq_base)
{
	uint8_t id[RR_IDEM_KEY_BYTES];
	uint64_t seq = 0;
	bool found = false;

	for (size_t i = 0; i < n; i++) {
		make_id(id, i);
		CHECK(rr_idindex_find(ix, id, &seq, &found) == RR_OK);
		CHECK(found && seq == seq_base + i);
	}

	for (size_t i = n; i < n + 3000; i++) {
		make_id(id, i);
		CHECK(rr_idindex_find(ix, id, &seq, &found) == RR_OK);
		CHECK(!found);
	}

	return 0;
}

static int test_round_trip(const uint8_t *key)
{
	static const size_t sizes[] = {0, 1, 2, 127, 128, 129, 256, 257, 10000};

	for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
		rr_idindex_t *ix = NULL;

		CHECK(fresh() == 0);
		CHECK(build(sizes[s], key, 100) == RR_OK);
		CHECK(rr_idindex_open(PATH, key, &ix) == RR_OK);
		CHECK(rr_idindex_count(ix) == sizes[s]);
		CHECK(rr_idindex_partition(ix) == 3 && rr_idindex_base_offset(ix) == 4096);

		if (sizes[s] > 0) {
			CHECK(rr_idindex_min_seq(ix) == 100 && rr_idindex_max_seq(ix) == 100 + sizes[s] - 1);
		}

		CHECK(check_all(ix, sizes[s], 100) == 0);
		rr_idindex_close(ix);
	}

	clean();
	return 0;
}

/* An encrypted file needs its key, and holds no id in the clear. */
static int test_encryption(void)
{
	rr_idindex_t *ix = NULL;
	uint8_t id[RR_IDEM_KEY_BYTES];
	static uint8_t bytes[1u << 20];
	rr_file_t f;
	size_t got = 0;

	CHECK(fresh() == 0);
	CHECK(build(1000, kek, 1) == RR_OK);
	CHECK(rr_idindex_open(PATH, NULL, &ix) == RR_ERR_CRYPTO && ix == NULL);
	CHECK(rr_idindex_open(PATH, other_kek, &ix) == RR_ERR_CRYPTO && ix == NULL);

	CHECK(rr_file_open(PATH, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_pread(&f, bytes, sizeof(bytes), 0, &got) == RR_OK && got > 1000);
	rr_file_close(&f);
	make_id(id, 5);

	for (size_t i = 0; i + RR_IDEM_KEY_BYTES <= got; i++) {
		CHECK(memcmp(bytes + i, id, RR_IDEM_KEY_BYTES) != 0);
	}

	/* The same ids in a file without encryption are there to see. */
	CHECK(build(1000, NULL, 1) == RR_OK);
	CHECK(rr_file_open(PATH, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_pread(&f, bytes, sizeof(bytes), 0, &got) == RR_OK);
	rr_file_close(&f);

	int seen = 0;

	for (size_t i = 0; i + RR_IDEM_KEY_BYTES <= got; i++) {
		seen |= memcmp(bytes + i, id, RR_IDEM_KEY_BYTES) == 0;
	}

	CHECK(seen);
	clean();
	return 0;
}

static int flip(uint64_t off)
{
	rr_file_t f;
	uint8_t b = 0;
	size_t got = 0;

	CHECK(rr_file_open(PATH, RR_FILE_READ | RR_FILE_WRITE, &f) == RR_OK);
	CHECK(rr_file_pread(&f, &b, 1, off, &got) == RR_OK && got == 1);
	b ^= 0x40u;
	CHECK(rr_file_pwrite(&f, &b, 1, off) == RR_OK);
	rr_file_close(&f);
	return 0;
}

/* Damage is found: at open for the header, the meta and the blobs, at a find for a page. */
static int test_damage(const uint8_t *key)
{
	rr_idindex_t *ix = NULL;
	uint8_t id[RR_IDEM_KEY_BYTES];
	uint64_t seq = 0;
	bool found = false;
	uint64_t size = 0;
	rr_file_t f;

	CHECK(fresh() == 0);
	CHECK(build(300, key, 1) == RR_OK);
	CHECK(flip(40) == 0);
	CHECK(rr_idindex_open(PATH, key, &ix) == RR_ERR_CORRUPT && ix == NULL);

	CHECK(build(300, key, 1) == RR_OK);
	CHECK(flip(128 + 3) == 0);
	CHECK(rr_idindex_open(PATH, key, &ix) == RR_ERR_CORRUPT && ix == NULL);

	/* The last byte is in the Bloom blob. */
	CHECK(build(300, key, 1) == RR_OK);
	CHECK(rr_file_open(PATH, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_size(&f, &size) == RR_OK);
	rr_file_close(&f);
	CHECK(flip(size - 1) == 0);
	CHECK(rr_idindex_open(PATH, key, &ix) != RR_OK && ix == NULL);

	/* A cut file is refused. */
	CHECK(build(300, key, 1) == RR_OK);
	CHECK(rr_file_open(PATH, RR_FILE_READ | RR_FILE_WRITE, &f) == RR_OK);
	CHECK(rr_file_truncate(&f, size - 5) == RR_OK);
	rr_file_close(&f);
	CHECK(rr_idindex_open(PATH, key, &ix) == RR_ERR_CORRUPT && ix == NULL);

	/* A damaged page opens, and fails for the ids on it only. */
	CHECK(build(300, key, 1) == RR_OK);
	CHECK(flip(192 + 100) == 0);
	CHECK(rr_idindex_open(PATH, key, &ix) == RR_OK);

	int bad = 0;
	int good = 0;

	for (size_t i = 0; i < 300; i++) {
		make_id(id, i);

		if (rr_idindex_find(ix, id, &seq, &found) == RR_OK) {
			good += found ? 1 : 0;
		} else {
			bad++;
		}
	}

	CHECK(bad > 0 && good > 0);
	rr_idindex_close(ix);
	clean();
	return 0;
}

static int test_write_rules(void)
{
	rr_idindex_entry_t e[2];
	rr_idindex_config_t cfg = {.path = PATH, .group_id = 1, .topic_id = 1};
	rr_idindex_t *ix = NULL;
	rr_file_t f;

	CHECK(fresh() == 0);
	CHECK(rr_idindex_open(PATH, NULL, &ix) == RR_ERR_NOT_FOUND);

	make_id(e[0].id, 1);
	make_id(e[1].id, 1);
	e[0].seq = 1;
	e[1].seq = 2;
	CHECK(rr_idindex_write(&cfg, e, 2) == RR_ERR_INVALID);
	CHECK(rr_idindex_open(PATH, NULL, &ix) == RR_ERR_NOT_FOUND);

	/* A temporary file that a crash left does not stop the next write. */
	CHECK(rr_file_open(PATH ".tmp", RR_FILE_WRITE | RR_FILE_CREATE, &f) == RR_OK);
	rr_file_close(&f);
	CHECK(build(10, NULL, 1) == RR_OK);
	CHECK(rr_idindex_open(PATH, NULL, &ix) == RR_OK);
	rr_idindex_close(ix);
	rr_idindex_close(NULL);
	clean();
	return 0;
}

int main(void)
{
	int rc = test_round_trip(NULL);

	if (rc == 0) {
		rc = test_round_trip(kek);
	}

	if (rc == 0) {
		rc = test_encryption();
	}

	if (rc == 0) {
		rc = test_damage(NULL);
	}

	if (rc == 0) {
		rc = test_damage(kek);
	}

	if (rc == 0) {
		rc = test_write_rules();
	}

	printf(rc == 0 ? "idindex: all tests passed\n" : "idindex: FAILED\n");
	return rc;
}
