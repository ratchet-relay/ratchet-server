/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/io_stats.h"
#include "ratchet/storage/votefile.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR "test_votefile.tmp"
#define FILE_PATH DIR "/vote.mta"
#define TMP_PATH DIR "/vote.mta.tmp"
#define GROUP 7u
#define VOTE_BYTES_TEST 36u /* the layout in votefile.h */

static void clean(void)
{
	rr_file_unlink(FILE_PATH);
	rr_file_unlink(TMP_PATH);
	rr_dir_remove(DIR);
}

static int read_all(const char *path, uint8_t *buf, size_t cap, size_t *len)
{
	rr_file_t f;

	CHECK(rr_file_open(path, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_pread(&f, buf, cap, 0, len) == RR_OK);
	rr_file_close(&f);
	return 0;
}

static int write_all(const char *path, const uint8_t *buf, size_t len)
{
	rr_file_t f;

	rr_file_unlink(path);
	CHECK(rr_file_open(path, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f) == RR_OK);
	CHECK(len == 0 || rr_file_pwrite(&f, buf, len, 0) == RR_OK);
	rr_file_close(&f);
	return 0;
}

static int same(const rr_vote_t *a, const rr_vote_t *b)
{
	return a->group_id == b->group_id && a->term == b->term && a->voted_for == b->voted_for &&
	       a->join_floor == b->join_floor;
}

static int is_init(const rr_vote_t *v)
{
	return v->group_id == GROUP && v->term == 0 && v->voted_for == 0 && v->join_floor == 0;
}

static int test_roundtrip(void)
{
	rr_vote_t v;
	rr_vote_t in;

	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);
	rr_vote_init(&v, GROUP);
	v.term = 1ull << 40;
	v.voted_for = 0x123456789ull;
	v.join_floor = UINT64_MAX;

#if defined(RR_BENCH) || defined(RR_TEST_HOOKS)
	rr_io_stats_t before;
	rr_io_stats_t after;

	rr_io_stats_get(&before);
#endif
	CHECK(rr_vote_save(DIR, &v) == RR_OK);
#if defined(RR_BENCH) || defined(RR_TEST_HOOKS)
	rr_io_stats_get(&after);
	/* The file and its folder: a vote is on disk once the save returns. */
	CHECK(after.sync_calls - before.sync_calls == 2);
	CHECK(after.write_calls - before.write_calls == 1);
	CHECK(after.write_bytes - before.write_bytes == VOTE_BYTES_TEST);
#endif

	rr_vote_init(&in, GROUP);
	CHECK(rr_vote_load(DIR, &in) == RR_OK && same(&v, &in));

	v.term++;
	v.voted_for = 3;
	v.join_floor = 0;
	CHECK(rr_vote_save(DIR, &v) == RR_OK);
	CHECK(rr_vote_load(DIR, &in) == RR_OK && same(&v, &in));

	uint8_t buf[64];
	size_t len = 0;

	CHECK(read_all(FILE_PATH, buf, sizeof(buf), &len) == 0 && len == VOTE_BYTES_TEST);
	clean();
	return 0;
}

static int test_missing(void)
{
	rr_vote_t in;

	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);
	rr_vote_init(&in, GROUP);
	in.term = 9;
	CHECK(rr_vote_load(DIR, &in) == RR_ERR_NOT_FOUND && is_init(&in));
	CHECK(rr_vote_load("no_such_dir.tmp", &in) == RR_ERR_NOT_FOUND && is_init(&in));
	clean();
	return 0;
}

/* A crash before the rename leaves the tmp file: the load reads the old file, a save replaces it.
 */
static int test_stale_tmp(void)
{
	rr_vote_t v;
	rr_vote_t in;

	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);
	rr_vote_init(&v, GROUP);
	v.term = 4;
	CHECK(write_all(TMP_PATH, (const uint8_t *) "junk", 4) == 0);
	rr_vote_init(&in, GROUP);
	CHECK(rr_vote_load(DIR, &in) == RR_ERR_NOT_FOUND);
	CHECK(rr_vote_save(DIR, &v) == RR_OK);

	v.term = 5;
	CHECK(write_all(TMP_PATH, (const uint8_t *) "torn", 4) == 0);
	CHECK(rr_vote_load(DIR, &in) == RR_OK && in.term == 4);
	CHECK(rr_vote_save(DIR, &v) == RR_OK);

	rr_file_t f;

	CHECK(rr_file_open(TMP_PATH, RR_FILE_READ, &f) == RR_ERR_NOT_FOUND);
	CHECK(rr_vote_load(DIR, &in) == RR_OK && same(&v, &in));
	clean();
	return 0;
}

/* Every cut, every flipped bit and a byte too many fail the load, never return wrong values. */
static int test_damage(void)
{
	rr_vote_t v;
	rr_vote_t in;
	uint8_t buf[VOTE_BYTES_TEST + 1];
	size_t len = 0;

	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);
	rr_vote_init(&v, GROUP);
	v.term = 77;
	v.voted_for = 2;
	v.join_floor = 1000;
	CHECK(rr_vote_save(DIR, &v) == RR_OK);
	CHECK(read_all(FILE_PATH, buf, sizeof(buf), &len) == 0 && len == VOTE_BYTES_TEST);
	rr_vote_init(&in, GROUP);

	for (size_t cut = 0; cut < len; cut++) {
		CHECK(write_all(FILE_PATH, buf, cut) == 0);
		CHECK(rr_vote_load(DIR, &in) == RR_ERR_CORRUPT && is_init(&in));
	}

	buf[len] = 0;
	CHECK(write_all(FILE_PATH, buf, len + 1) == 0);
	CHECK(rr_vote_load(DIR, &in) == RR_ERR_CORRUPT && is_init(&in));

	for (size_t i = 0; i < len * 8u; i++) {
		buf[i / 8u] ^= (uint8_t) (1u << (i % 8u));
		CHECK(write_all(FILE_PATH, buf, len) == 0);
		CHECK(rr_vote_load(DIR, &in) == RR_ERR_CORRUPT && is_init(&in));
		buf[i / 8u] ^= (uint8_t) (1u << (i % 8u));
	}

	CHECK(write_all(FILE_PATH, buf, len) == 0);
	CHECK(rr_vote_load(DIR, &in) == RR_OK && same(&v, &in));
	clean();
	return 0;
}

/* A file of another group, with a good CRC, is refused. */
static int test_other_group(void)
{
	rr_vote_t v;
	rr_vote_t in;

	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);
	rr_vote_init(&v, GROUP + 1u);
	v.term = 3;
	CHECK(rr_vote_save(DIR, &v) == RR_OK);
	rr_vote_init(&in, GROUP);
	CHECK(rr_vote_load(DIR, &in) == RR_ERR_CORRUPT && is_init(&in));
	clean();
	return 0;
}

static int test_invalid(void)
{
	char dir[600];
	rr_vote_t v;

	memset(dir, 'a', sizeof(dir) - 1);
	dir[sizeof(dir) - 1] = '\0';
	rr_vote_init(&v, GROUP);
	CHECK(rr_vote_save(dir, &v) == RR_ERR_INVALID);
	CHECK(rr_vote_load(dir, &v) == RR_ERR_INVALID && is_init(&v));
	CHECK(rr_vote_save("no_such_dir.tmp", &v) != RR_OK);
	return 0;
}

int main(void)
{
	if (test_roundtrip() != 0 || test_missing() != 0 || test_stale_tmp() != 0 ||
	    test_damage() != 0 || test_other_group() != 0 || test_invalid() != 0) {
		clean();
		return 1;
	}

	puts("votefile: ok");
	return 0;
}
