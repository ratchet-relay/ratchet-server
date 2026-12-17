/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/format/block.h"
#include "ratchet/format/file_header.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/segment.h"
#include "ratchet/storage/segment_files.h"
#include "ratchet/storage/seqindex.h"
#include "ratchet/storage/topic_reader.h"

static uint8_t segment_buf[RR_SEGMENT_BUF_BYTES];

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define PARTS 3u

#define DIR "test_topic_reader_dir"

#define BIG_BYTES (4u * 1024u * 1024u)

static uint8_t kek[RR_KEY_BYTES];

static void cleanup(void)
{
	for (uint32_t p = 0; p < PARTS + 2u; p++) {
		uint64_t *bases = NULL;
		size_t n = 0;
		char pdir[256];

		if (rr_segment_list(DIR, p, &bases, &n) != RR_OK) {
			continue;
		}

		for (size_t i = 0; i < n; i++) {
			char path[256];

			if (rr_segment_file_path(DIR, p, bases[i], path, sizeof(path)) == RR_OK) {
				rr_file_unlink(path);
			}

			if (rr_seqindex_path(DIR, p, bases[i], path, sizeof(path)) == RR_OK) {
				rr_file_unlink(path);
			}
		}

		rr_free(bases);

		if (rr_segment_part_dir(DIR, p, pdir, sizeof(pdir)) == RR_OK) {
			rr_dir_remove(pdir);
		}
	}

	rr_dir_remove(DIR);
}

static int part_dir(uint32_t p)
{
	char pdir[256];

	CHECK(rr_segment_part_dir(DIR, p, pdir, sizeof(pdir)) == RR_OK);
	CHECK(rr_dir_create_all(pdir) == RR_OK);
	return 0;
}

static int make_segment(uint32_t p, uint64_t base, const uint8_t *k, rr_segment_t **out)
{
	char path[256];
	rr_segment_config_t cfg = {0};

	CHECK(part_dir(p) == 0);
	CHECK(rr_segment_file_path(DIR, p, base, path, sizeof(path)) == RR_OK);
	cfg.path = path;
	cfg.group_id = 1;
	cfg.segment_id = p;
	cfg.base_offset = base;
	cfg.partition_map_version = 1;
	cfg.kek = k;
	CHECK(rr_segment_create(&cfg, out) == RR_OK);
	return 0;
}

static int create_all(const uint8_t *k, rr_segment_t **segs)
{
	CHECK(rr_dir_create_all(DIR) == RR_OK);

	for (uint32_t p = 0; p < PARTS; p++) {
		CHECK(make_segment(p, 0, k, &segs[p]) == 0);
	}

	return 0;
}

/* Close the full segment of a partition and go on in a new file that starts where it ended. */
static int roll(rr_segment_t **segs, uint32_t p, const uint8_t *k)
{
	rr_segment_t *fresh = NULL;

	CHECK(rr_segment_sync(segs[p]) == RR_OK);
	CHECK(make_segment(p, rr_segment_next_offset(segs[p]), k, &fresh) == 0);
	rr_segment_close(segs[p]);
	segs[p] = fresh;
	return 0;
}

/* Message seq goes to partition seq % PARTS, as one record. The value holds the sequence. */
static int append_seq(rr_segment_t **segs, uint64_t seq)
{
	uint8_t value[8];
	rr_message_view_t m = {0};

	memcpy(value, &seq, sizeof(value));
	m.topic_seq = seq;
	m.commit_ts_us = 1000u + seq;
	m.key = "k";
	m.key_len = 1;
	m.value = value;
	m.value_len = sizeof(value);

	rr_offset_t last;

	CHECK(rr_segment_append_batch(segs[seq % PARTS], segment_buf, &m, 1, &last) == RR_OK);
	return 0;
}

static int append_range(rr_segment_t **segs, uint64_t first, uint64_t last)
{
	for (uint64_t s = first; s <= last; s++) {
		CHECK(append_seq(segs, s) == 0);
	}

	return 0;
}

static int expect_range(rr_topic_reader_t *r, uint64_t limit, uint64_t first, uint64_t last)
{
	for (uint64_t s = first; s <= last; s++) {
		rr_topic_msg_t m;
		bool got = false;
		uint64_t v;

		CHECK(rr_topic_reader_next(r, limit, &m, &got) == RR_OK);
		CHECK(got);
		CHECK(m.topic_seq == s);
		CHECK(m.partition == s % PARTS);
		CHECK(m.commit_ts_us == 1000u + s);
		CHECK(m.key_len == 1 && m.key[0] == 'k');
		CHECK(m.value_len == sizeof(v));
		memcpy(&v, m.value, sizeof(v));
		CHECK(v == s);
	}

	return 0;
}

static int expect_none(rr_topic_reader_t *r, uint64_t limit)
{
	rr_topic_msg_t m;
	bool got = true;

	CHECK(rr_topic_reader_next(r, limit, &m, &got) == RR_OK);
	CHECK(!got);
	return 0;
}

static int test_merge_and_start(const uint8_t *k)
{
	rr_segment_t *segs[PARTS];
	rr_topic_reader_t *r;

	cleanup();
	CHECK(create_all(k, segs) == 0);
	CHECK(append_range(segs, 1, 40) == 0);

	CHECK(rr_topic_reader_open(DIR, PARTS, k, 1, &r) == RR_OK);
	CHECK(expect_range(r, 41, 1, 40) == 0);
	CHECK(expect_none(r, 41) == 0);
	rr_topic_reader_close(r);

	CHECK(rr_topic_reader_open(DIR, PARTS, k, 17, &r) == RR_OK);
	CHECK(expect_range(r, 41, 17, 40) == 0);
	rr_topic_reader_close(r);

	CHECK(rr_topic_reader_open(DIR, PARTS, k, 41, &r) == RR_OK);
	CHECK(expect_none(r, 100) == 0);
	rr_topic_reader_close(r);

	for (uint32_t p = 0; p < PARTS; p++) {
		rr_segment_close(segs[p]);
	}

	cleanup();
	return 0;
}

static int test_limit_and_growth(const uint8_t *k)
{
	rr_segment_t *segs[PARTS];
	rr_topic_reader_t *r;

	cleanup();
	CHECK(create_all(k, segs) == 0);
	CHECK(append_range(segs, 1, 12) == 0);
	CHECK(rr_topic_reader_open(DIR, PARTS, k, 1, &r) == RR_OK);

	CHECK(expect_range(r, 10, 1, 9) == 0);
	CHECK(expect_none(r, 10) == 0);
	CHECK(expect_range(r, 13, 10, 12) == 0);
	CHECK(expect_none(r, 13) == 0);

	CHECK(append_range(segs, 13, 20) == 0);
	CHECK(expect_none(r, 13) == 0);
	CHECK(expect_range(r, 21, 13, 20) == 0);
	CHECK(expect_none(r, 21) == 0);

	rr_topic_reader_close(r);

	for (uint32_t p = 0; p < PARTS; p++) {
		rr_segment_close(segs[p]);
	}

	cleanup();
	return 0;
}

static int test_partial_tail(const uint8_t *k)
{
	rr_segment_t *segs[PARTS];
	rr_topic_reader_t *r;

	cleanup();
	CHECK(create_all(k, segs) == 0);
	CHECK(append_range(segs, 1, 9) == 0);

	char path[256];

	CHECK(rr_segment_file_path(DIR, 1, 0, path, sizeof(path)) == RR_OK);

	FILE *f = fopen(path, "ab");

	CHECK(f != NULL);

	uint8_t junk[20] = {0x11, 0x22, 0x33};

	CHECK(fwrite(junk, 1, sizeof(junk), f) == sizeof(junk));
	CHECK(fclose(f) == 0);

	CHECK(rr_topic_reader_open(DIR, PARTS, k, 1, &r) == RR_OK);
	CHECK(expect_range(r, 10, 1, 9) == 0);
	CHECK(expect_none(r, 10) == 0);
	rr_topic_reader_close(r);

	for (uint32_t p = 0; p < PARTS; p++) {
		rr_segment_close(segs[p]);
	}

	cleanup();
	return 0;
}

/* A file whose first block is still being written is not torn: the reader waits for the block. */
static int test_partial_first_block(const uint8_t *k)
{
	rr_segment_t *segs[PARTS];
	rr_topic_reader_t *r;
	char path[256];

	cleanup();
	CHECK(create_all(k, segs) == 0);
	CHECK(rr_segment_file_path(DIR, 1, 0, path, sizeof(path)) == RR_OK);

	FILE *f = fopen(path, "ab");

	CHECK(f != NULL);

	uint8_t junk[20] = {0x11, 0x22, 0x33};

	CHECK(fwrite(junk, 1, sizeof(junk), f) == sizeof(junk));
	CHECK(fclose(f) == 0);
	CHECK(rr_topic_reader_open(DIR, PARTS, k, 1, &r) == RR_OK);
	CHECK(expect_none(r, 10) == 0);
	rr_topic_reader_close(r);

	for (uint32_t p = 0; p < PARTS; p++) {
		rr_segment_close(segs[p]);
	}

	cleanup();
	return 0;
}

static int test_peek(void)
{
	rr_segment_t *segs[PARTS];
	rr_topic_reader_t *r;
	rr_topic_msg_t m;
	bool got = false;

	cleanup();
	CHECK(create_all(NULL, segs) == 0);
	CHECK(append_range(segs, 1, 6) == 0);
	CHECK(rr_topic_reader_open(DIR, PARTS, NULL, 1, &r) == RR_OK);

	CHECK(rr_topic_reader_peek(r, 7, &m, &got) == RR_OK && got && m.topic_seq == 1);
	CHECK(rr_topic_reader_peek(r, 7, &m, &got) == RR_OK && got && m.topic_seq == 1);
	CHECK(rr_topic_reader_next(r, 7, &m, &got) == RR_OK && got && m.topic_seq == 1);
	CHECK(rr_topic_reader_peek(r, 7, &m, &got) == RR_OK && got && m.topic_seq == 2);
	CHECK(rr_topic_reader_next(r, 7, &m, &got) == RR_OK && got && m.topic_seq == 2);
	CHECK(expect_range(r, 7, 3, 6) == 0);
	CHECK(rr_topic_reader_peek(r, 7, &m, &got) == RR_OK && !got);
	rr_topic_reader_close(r);

	for (uint32_t p = 0; p < PARTS; p++) {
		rr_segment_close(segs[p]);
	}

	cleanup();
	return 0;
}

static int test_errors(void)
{
	rr_topic_reader_t *r = NULL;
	rr_segment_t *segs[PARTS];

	cleanup();
	CHECK(rr_topic_reader_open("test_topic_reader_none", 1, NULL, 1, &r) == RR_ERR_NOT_FOUND);
	CHECK(rr_topic_reader_open(NULL, 1, NULL, 1, &r) == RR_ERR_INVALID);
	CHECK(rr_topic_reader_open(DIR, 0, NULL, 1, &r) == RR_ERR_INVALID);

	CHECK(create_all(NULL, segs) == 0);
	CHECK(rr_topic_reader_open(DIR, PARTS + 1u, NULL, 1, &r) == RR_ERR_NOT_FOUND);

	for (uint32_t p = 0; p < PARTS; p++) {
		rr_segment_close(segs[p]);
	}

	cleanup();
	return 0;
}

/* Sequences 1 to 12, then a roll of every partition, then 13 to 24, then a roll of one, 25 to 30.
 */
static int test_rolled_files(const uint8_t *k)
{
	rr_segment_t *segs[PARTS];
	rr_topic_reader_t *early;
	rr_topic_reader_t *r;

	cleanup();
	CHECK(create_all(k, segs) == 0);
	CHECK(append_range(segs, 1, 12) == 0);
	CHECK(rr_topic_reader_open(DIR, PARTS, k, 1, &early) == RR_OK);
	CHECK(expect_range(early, 13, 1, 12) == 0);
	CHECK(expect_none(early, 13) == 0);

	for (uint32_t p = 0; p < PARTS; p++) {
		CHECK(roll(segs, p, k) == 0);
	}

	CHECK(expect_none(early, 13) == 0);
	CHECK(append_range(segs, 13, 24) == 0);
	CHECK(expect_range(early, 25, 13, 24) == 0);
	CHECK(roll(segs, 1, k) == 0);
	CHECK(append_range(segs, 25, 30) == 0);
	CHECK(expect_range(early, 31, 25, 30) == 0);
	CHECK(expect_none(early, 31) == 0);
	rr_topic_reader_close(early);

	CHECK(rr_topic_reader_open(DIR, PARTS, k, 1, &r) == RR_OK);
	CHECK(expect_range(r, 31, 1, 30) == 0);
	rr_topic_reader_close(r);

	CHECK(rr_topic_reader_open(DIR, PARTS, k, 20, &r) == RR_OK);
	CHECK(expect_range(r, 31, 20, 30) == 0);
	rr_topic_reader_close(r);

	for (uint32_t p = 0; p < PARTS; p++) {
		rr_segment_close(segs[p]);
	}

	cleanup();
	return 0;
}

/* A file the writer has made but not yet given a header is not there yet: no error, no skip. */
static int test_new_file_without_header(void)
{
	rr_segment_t *segs[PARTS];
	rr_topic_reader_t *r;
	char path[256];

	cleanup();
	CHECK(create_all(NULL, segs) == 0);
	CHECK(append_range(segs, 1, 3) == 0);
	CHECK(rr_segment_sync(segs[1]) == RR_OK);
	CHECK(rr_topic_reader_open(DIR, PARTS, NULL, 1, &r) == RR_OK);
	CHECK(expect_range(r, 4, 1, 3) == 0);

	CHECK(rr_segment_file_path(DIR, 1, rr_segment_next_offset(segs[1]), path, sizeof(path)) ==
	      RR_OK);

	FILE *f = fopen(path, "wb");

	CHECK(f != NULL);
	CHECK(fclose(f) == 0);
	CHECK(expect_none(r, 4) == 0);
	rr_topic_reader_close(r);

	for (uint32_t p = 0; p < PARTS; p++) {
		rr_segment_close(segs[p]);
	}

	cleanup();
	return 0;
}

static int test_file_list_and_torn(void)
{
	uint64_t *bases = NULL;
	size_t n = 0;
	char path[256];
	bool dropped = true;
	FILE *f;

	cleanup();
	CHECK(rr_dir_create_all(DIR) == RR_OK);
	CHECK(part_dir(1) == 0 && part_dir(2) == 0);

	const uint64_t made[] = {500, 0, 70};

	for (size_t i = 0; i < 3; i++) {
		CHECK(rr_segment_file_path(DIR, 2, made[i], path, sizeof(path)) == RR_OK);
		f = fopen(path, "wb");
		CHECK(f != NULL && fclose(f) == 0);
	}

	CHECK(rr_segment_file_path(DIR, 1, 9, path, sizeof(path)) == RR_OK);
	f = fopen(path, "wb");
	CHECK(f != NULL && fclose(f) == 0);
	f = fopen(DIR "/00002/7.prt", "wb");
	CHECK(f != NULL && fclose(f) == 0);
	f = fopen(DIR "/00002/notes.txt", "wb");
	CHECK(f != NULL && fclose(f) == 0);

	CHECK(rr_segment_list(DIR, 2, &bases, &n) == RR_OK);
	CHECK(n == 3 && bases[0] == 0 && bases[1] == 70 && bases[2] == 500);
	rr_free(bases);
	CHECK(rr_segment_list(DIR, 5, &bases, &n) == RR_OK && n == 0 && bases == NULL);

	/* An empty file and a short file are torn. */
	CHECK(rr_segment_file_path(DIR, 2, 500, path, sizeof(path)) == RR_OK);
	CHECK(rr_segment_drop_torn(path, 500, 500, &dropped) == RR_OK && dropped);
	CHECK(rr_segment_list(DIR, 2, &bases, &n) == RR_OK && n == 2);
	rr_free(bases);
	CHECK(rr_segment_file_path(DIR, 2, 70, path, sizeof(path)) == RR_OK);
	f = fopen(path, "wb");
	CHECK(f != NULL && fwrite("abc", 1, 3, f) == 3 && fclose(f) == 0);
	CHECK(rr_segment_drop_torn(path, 0, 0, &dropped) == RR_OK && dropped);

	/* A header of zeros is torn, a header with content is not. */
	CHECK(rr_segment_file_path(DIR, 2, 0, path, sizeof(path)) == RR_OK);
	f = fopen(path, "wb");

	uint8_t zeros[RR_FILE_HEADER_BYTES] = {0};

	CHECK(f != NULL && fwrite(zeros, 1, sizeof(zeros), f) == sizeof(zeros) && fclose(f) == 0);

	/* The same file below the synced offset held messages: it stays. */
	CHECK(rr_segment_drop_torn(path, 0, 1, &dropped) == RR_ERR_CORRUPT && !dropped);
	CHECK(rr_segment_list(DIR, 2, &bases, &n) == RR_OK && n == 1 && bases[0] == 0);
	rr_free(bases);
	CHECK(rr_segment_drop_torn(path, 0, 0, &dropped) == RR_OK && dropped);

	rr_segment_t *seg;

	CHECK(make_segment(2, 0, NULL, &seg) == 0);
	rr_segment_close(seg);
	CHECK(rr_segment_drop_torn(path, 0, 0, &dropped) == RR_OK && !dropped);
	CHECK(rr_segment_drop_torn(DIR "/00002/00000000000000000099.prt", 0, 0, &dropped) ==
	          RR_ERR_NOT_FOUND &&
	      !dropped);

	rr_file_unlink(DIR "/00002/7.prt");
	rr_file_unlink(DIR "/00002/notes.txt");
	cleanup();
	return 0;
}

#define FIND_ROUNDS 10u
#define FIND_PER_ROUND 30u

/* Ten rolls of every partition. Partition p of round k holds 10 messages and starts at offset 10k.
 */
static int test_find_many_files(const uint8_t *k)
{
	rr_segment_t *segs[PARTS];
	rr_topic_reader_t *r;
	uint64_t base = 0;
	const uint64_t total = FIND_ROUNDS * FIND_PER_ROUND;

	cleanup();
	CHECK(create_all(k, segs) == 0);

	for (uint32_t round = 0; round < FIND_ROUNDS; round++) {
		CHECK(append_range(segs, round * FIND_PER_ROUND + 1u, (round + 1u) * FIND_PER_ROUND) == 0);

		for (uint32_t p = 0; p < PARTS; p++) {
			CHECK(roll(segs, p, k) == 0);
		}
	}

	/* The newest file of each partition is empty: it counts as after every sequence. */
	CHECK(rr_segment_find(DIR, 1, 0, &base) == RR_OK && base == 0);
	CHECK(rr_segment_find(DIR, 1, 1, &base) == RR_OK && base == 0);
	CHECK(rr_segment_find(DIR, 1, 30, &base) == RR_OK && base == 0);
	CHECK(rr_segment_find(DIR, 1, 31, &base) == RR_OK && base == 10);
	CHECK(rr_segment_find(DIR, 1, 95, &base) == RR_OK && base == 30);
	CHECK(rr_segment_find(DIR, 2, 92, &base) == RR_OK && base == 30);
	CHECK(rr_segment_find(DIR, 2, 91, &base) == RR_OK && base == 20);
	CHECK(rr_segment_find(DIR, 0, 3, &base) == RR_OK && base == 0);
	CHECK(rr_segment_find(DIR, 0, 100000, &base) == RR_OK && base == 90);
	CHECK(rr_segment_find(DIR, 7, 1, &base) == RR_ERR_NOT_FOUND);

	const uint64_t from[] = {1, 2, 31, 95, 150, 299, 300};

	for (size_t i = 0; i < sizeof(from) / sizeof(from[0]); i++) {
		CHECK(rr_topic_reader_open(DIR, PARTS, k, from[i], &r) == RR_OK);
		CHECK(expect_range(r, total + 1u, from[i], total) == 0);
		CHECK(expect_none(r, total + 1u) == 0);
		rr_topic_reader_close(r);
	}

	CHECK(rr_topic_reader_open(DIR, PARTS, k, total + 1u, &r) == RR_OK);
	CHECK(expect_none(r, total + 100u) == 0);
	rr_topic_reader_close(r);

	for (uint32_t p = 0; p < PARTS; p++) {
		rr_segment_close(segs[p]);
	}

	cleanup();
	return 0;
}

#define INDEX_MESSAGES 4500u
#define INDEX_NEWER 30u

static int flip_byte(const char *path, uint64_t off)
{
	rr_file_t f = {.fd = -1};
	uint8_t b = 0;
	size_t n = 0;

	CHECK(rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE, &f) == RR_OK);
	CHECK(rr_file_pread(&f, &b, 1, off, &n) == RR_OK && n == 1);
	b ^= 0x40u;
	CHECK(rr_file_pwrite(&f, &b, 1, off) == RR_OK);
	rr_file_close(&f);
	return 0;
}

/* Many small blocks per file, every file sealed with an index, then a newer file with none. */
static int make_indexed(const uint8_t *k, rr_segment_t **segs)
{
	CHECK(create_all(k, segs) == 0);
	CHECK(append_range(segs, 1, INDEX_MESSAGES) == 0);

	for (uint32_t p = 0; p < PARTS; p++) {
		char seg[256];
		char idx[256];
		rr_seqindex_t *ix = NULL;
		uint64_t size = 0;
		rr_file_t f = {.fd = -1};

		CHECK(roll(segs, p, k) == 0);
		CHECK(rr_segment_file_path(DIR, p, 0, seg, sizeof(seg)) == RR_OK);
		CHECK(rr_seqindex_path(DIR, p, 0, idx, sizeof(idx)) == RR_OK);
		CHECK(rr_seqindex_build(seg, idx) == RR_OK);
		CHECK(rr_file_open(seg, RR_FILE_READ, &f) == RR_OK && rr_file_size(&f, &size) == RR_OK);
		rr_file_close(&f);
		CHECK(rr_seqindex_open(idx, p, 0, size, &ix) == RR_OK);
		CHECK(rr_seqindex_count(ix) >= 3);
		rr_seqindex_close(ix);
	}

	CHECK(append_range(segs, INDEX_MESSAGES + 1u, INDEX_MESSAGES + INDEX_NEWER) == 0);
	return 0;
}

/* A read that starts late does not touch the blocks before the index entry: a bad block there is
 * not met. A read from the start, or a file without a usable index, meets it. */
static int test_index_seek(const uint8_t *k)
{
	rr_segment_t *segs[PARTS];
	rr_topic_reader_t *r;
	rr_topic_msg_t m;
	bool got = false;
	char seg[256];
	char idx[256];
	const uint64_t total = INDEX_MESSAGES + INDEX_NEWER;

	cleanup();
	CHECK(make_indexed(k, segs) == 0);

	CHECK(rr_topic_reader_open(DIR, PARTS, k, 1, &r) == RR_OK);
	CHECK(expect_range(r, total + 1u, 1, total) == 0);
	rr_topic_reader_close(r);

	CHECK(rr_topic_reader_open(DIR, PARTS, k, 4000, &r) == RR_OK);
	CHECK(expect_range(r, total + 1u, 4000, total) == 0);
	rr_topic_reader_close(r);

	/* A damaged index is not used and does no harm. */
	CHECK(rr_seqindex_path(DIR, 2, 0, idx, sizeof(idx)) == RR_OK);
	CHECK(flip_byte(idx, 200) == 0);
	CHECK(rr_topic_reader_open(DIR, PARTS, k, 4000, &r) == RR_OK);
	CHECK(expect_range(r, total + 1u, 4000, total) == 0);
	rr_topic_reader_close(r);

	/* Damage the first block of partition 1. */
	CHECK(rr_segment_file_path(DIR, 1, 0, seg, sizeof(seg)) == RR_OK);
	CHECK(flip_byte(seg, RR_FILE_HEADER_BYTES + RR_BLOCK_HEADER_BYTES + 3u) == 0);

	CHECK(rr_topic_reader_open(DIR, PARTS, k, 1, &r) == RR_OK);
	CHECK(rr_topic_reader_next(r, total + 1u, &m, &got) != RR_OK);
	rr_topic_reader_close(r);

	CHECK(rr_topic_reader_open(DIR, PARTS, k, 4000, &r) == RR_OK);
	CHECK(rr_topic_reader_next(r, total + 1u, &m, &got) == RR_OK && got && m.topic_seq == 4000);
	rr_topic_reader_close(r);

	/* Without its index the same read scans from the start and meets the damage. */
	CHECK(rr_seqindex_path(DIR, 1, 0, idx, sizeof(idx)) == RR_OK);
	CHECK(rr_file_unlink(idx) == RR_OK);
	CHECK(rr_topic_reader_open(DIR, PARTS, k, 4000, &r) == RR_OK);
	CHECK(rr_topic_reader_next(r, total + 1u, &m, &got) != RR_OK);
	rr_topic_reader_close(r);

	for (uint32_t p = 0; p < PARTS; p++) {
		rr_segment_close(segs[p]);
	}

	cleanup();
	return 0;
}

static uint64_t first_match(uint32_t part, uint64_t ts)
{
	uint64_t s = ts > 1000u ? ts - 1000u : 1u;

	while (s % PARTS != part) {
		s++;
	}

	return s;
}

static int test_time_hint(const uint8_t *k)
{
	rr_segment_t *segs[PARTS];
	const uint64_t last = INDEX_MESSAGES + INDEX_NEWER;
	const uint64_t times[] = {1, 1001, 3000, 5400, 5500, 5530, 5531, 100000};

	cleanup();
	CHECK(make_indexed(k, segs) == 0);

	for (uint32_t p = 0; p < PARTS; p++) {
		uint64_t seq = 0;
		bool has = false;

		for (size_t i = 0; i < sizeof(times) / sizeof(times[0]); i++) {
			uint64_t want = first_match(p, times[i]);

			CHECK(rr_segment_time_hint(DIR, p, times[i], &seq, &has) == RR_OK && has);

			/* Never past the first message of the partition that matches. */
			CHECK(want > last ? seq <= last : seq <= want);
			CHECK(seq % PARTS == p);
		}

		/* A late time skips the early blocks. */
		CHECK(rr_segment_time_hint(DIR, p, 1000u + 4400u, &seq, &has) == RR_OK && has);
		CHECK(seq > 2000);

		/* Before everything: the first message of the partition. */
		CHECK(rr_segment_time_hint(DIR, p, 1, &seq, &has) == RR_OK && has);
		CHECK(seq == (p == 0 ? PARTS : p));
	}

	/* Inside the newest file, which has no index: its first message. */
	uint64_t seq = 0;
	bool has = false;

	CHECK(rr_segment_time_hint(DIR, 0, 1000u + last, &seq, &has) == RR_OK && has);
	CHECK(seq > INDEX_MESSAGES);

	CHECK(rr_segment_time_hint(DIR, 7, 5, &seq, &has) == RR_OK && !has);

	for (uint32_t p = 0; p < PARTS; p++) {
		rr_segment_close(segs[p]);
	}

	cleanup();
	return 0;
}

static uint64_t segment_mem(void)
{
	rr_mem_stats_t s;

	rr_mem_get_stats(RR_MEM_SEGMENT, &s);
	return s.used_bytes;
}

static uint64_t segment_allocs(void)
{
	rr_mem_stats_t s;

	rr_mem_get_stats(RR_MEM_SEGMENT, &s);
	return s.alloc_calls;
}

/* One message in its own block. */
static int append_sized(rr_segment_t *seg, uint64_t seq, uint32_t value_len)
{
	static uint8_t value[BIG_BYTES];
	rr_message_view_t m = {0};
	rr_offset_t last;

	CHECK(value_len <= sizeof(value));
	m.topic_seq = seq;
	m.commit_ts_us = 1000u + seq;
	m.value = value;
	m.value_len = value_len;
	CHECK(rr_segment_append_batch(seg, segment_buf, &m, 1, &last) == RR_OK);
	return 0;
}

static int read_sized(rr_topic_reader_t *r, uint64_t seq, uint32_t value_len)
{
	rr_topic_msg_t m;
	bool got = false;

	CHECK(rr_topic_reader_next(r, seq + 1u, &m, &got) == RR_OK && got);
	CHECK(m.topic_seq == seq && m.value_len == value_len);
	return 0;
}

static int test_large_buffer(const uint8_t *k)
{
	rr_segment_t *seg = NULL;
	rr_topic_reader_t *r;
	rr_record_t rec = {0};
	size_t full_size = 0;
	uint32_t full = RR_SEGMENT_BLOCK_DEFAULT_BYTES - RR_BLOCK_CRC_BYTES;

	/* The value that makes a record fill a default block to the last byte. */
	rec.value = segment_buf;
	rec.value_len = full / 2u;
	CHECK(rr_record_size(&rec, &full_size) == RR_OK);
	full -= (uint32_t) full_size - rec.value_len;
	rec.value_len = full;
	CHECK(rr_record_size(&rec, &full_size) == RR_OK);
	CHECK(full_size == RR_SEGMENT_BLOCK_DEFAULT_BYTES - RR_BLOCK_CRC_BYTES);

	cleanup();
	CHECK(rr_dir_create_all(DIR) == RR_OK);
	CHECK(make_segment(0, 0, k, &seg) == 0);
	CHECK(append_sized(seg, 1, BIG_BYTES) == 0);
	CHECK(append_sized(seg, 2, 8) == 0);
	CHECK(append_sized(seg, 3, full) == 0);
	CHECK(append_sized(seg, 4, full) == 0);
	CHECK(append_sized(seg, 5, BIG_BYTES) == 0);
	CHECK(rr_topic_reader_open(DIR, 1, k, 1, &r) == RR_OK);

	uint64_t idle = segment_mem();

	CHECK(read_sized(r, 1, BIG_BYTES) == 0);
	CHECK(segment_mem() >= idle + BIG_BYTES);
	CHECK(read_sized(r, 2, 8) == 0);
	CHECK(segment_mem() < idle + 4096u);

	/* A full default block keeps its buffer for the next one. */
	CHECK(read_sized(r, 3, full) == 0);

	uint64_t allocs = segment_allocs();

	CHECK(read_sized(r, 4, full) == 0);
	CHECK(segment_allocs() == allocs);

	/* A reader that waits at the end holds no large buffer. */
	CHECK(read_sized(r, 5, BIG_BYTES) == 0);
	CHECK(segment_mem() >= idle + BIG_BYTES);
	CHECK(expect_none(r, 6) == 0);
	CHECK(segment_mem() == idle);

	rr_topic_reader_close(r);
	rr_segment_close(seg);
	cleanup();
	return 0;
}

int main(void)
{
	memset(kek, 0x5A, sizeof(kek));

	CHECK(test_merge_and_start(NULL) == 0);
	CHECK(test_merge_and_start(kek) == 0);
	CHECK(test_limit_and_growth(NULL) == 0);
	CHECK(test_limit_and_growth(kek) == 0);
	CHECK(test_partial_tail(NULL) == 0);
	CHECK(test_partial_tail(kek) == 0);
	CHECK(test_partial_first_block(NULL) == 0);
	CHECK(test_partial_first_block(kek) == 0);
	CHECK(test_peek() == 0);
	CHECK(test_errors() == 0);
	CHECK(test_rolled_files(NULL) == 0);
	CHECK(test_rolled_files(kek) == 0);
	CHECK(test_new_file_without_header() == 0);
	CHECK(test_file_list_and_torn() == 0);
	CHECK(test_find_many_files(NULL) == 0);
	CHECK(test_find_many_files(kek) == 0);
	CHECK(test_index_seek(NULL) == 0);
	CHECK(test_index_seek(kek) == 0);
	CHECK(test_time_hint(NULL) == 0);
	CHECK(test_time_hint(kek) == 0);
	CHECK(test_large_buffer(NULL) == 0);
	CHECK(test_large_buffer(kek) == 0);
	return 0;
}
