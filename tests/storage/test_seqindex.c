/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/segment.h"
#include "ratchet/storage/segment_files.h"
#include "ratchet/storage/seqindex.h"

static uint8_t segment_buf[RR_SEGMENT_BUF_BYTES];

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR_NAME "testdata/seqindex"
#define MESSAGES 200u
#define VALUE_BYTES 4000u

static const uint8_t kek[RR_KEY_BYTES] = {1, 2, 3, 4, 5, 6, 7, 8};

static uint64_t ts_of(uint64_t seq)
{
	return 1000u + seq * 10u;
}

static void clean(void)
{
	char pdir[256];
	char path[256];

	for (uint64_t base = 0; base < 2; base++) {
		if (rr_segment_file_path(DIR_NAME, 0, base * 1000u, path, sizeof(path)) == RR_OK) {
			(void) rr_file_unlink(path);
		}

		if (rr_seqindex_path(DIR_NAME, 0, base * 1000u, path, sizeof(path)) == RR_OK) {
			(void) rr_file_unlink(path);
			(void) strcat(path, ".tmp");
			(void) rr_file_unlink(path);
		}
	}

	if (rr_segment_part_dir(DIR_NAME, 0, pdir, sizeof(pdir)) == RR_OK) {
		(void) rr_dir_remove(pdir);
	}

	(void) rr_dir_remove(DIR_NAME);
}

/* One message a block, so the file has many small blocks. */
static int write_segment(const uint8_t *k, uint64_t base, char *path, size_t cap)
{
	uint8_t value[VALUE_BYTES] = {0};
	char pdir[256];
	rr_segment_config_t cfg = {0};
	rr_segment_t *seg = NULL;

	CHECK(rr_segment_part_dir(DIR_NAME, 0, pdir, sizeof(pdir)) == RR_OK);
	CHECK(rr_dir_create_all(pdir) == RR_OK);
	CHECK(rr_segment_file_path(DIR_NAME, 0, base, path, cap) == RR_OK);
	cfg.path = path;
	cfg.group_id = 1;
	cfg.segment_id = 0;
	cfg.base_offset = base;
	cfg.partition_map_version = 1;
	cfg.topic_id = 7;
	cfg.kek = k;
	CHECK(rr_segment_create(&cfg, &seg) == RR_OK);

	for (uint64_t i = 1; i <= MESSAGES; i++) {
		rr_message_view_t m = {0};
		rr_offset_t last;

		m.topic_seq = i;
		m.commit_ts_us = ts_of(i);
		m.key = "k";
		m.key_len = 1;
		m.value = value;
		m.value_len = sizeof(value);
		CHECK(rr_segment_append_batch(seg, segment_buf, &m, 1, &last) == RR_OK);
	}

	CHECK(rr_segment_sync(seg) == RR_OK);
	rr_segment_close(seg);
	return 0;
}

static int file_bytes(const char *path, uint8_t *buf, size_t cap, uint64_t *size)
{
	rr_file_t f = {.fd = -1};
	size_t n = 0;

	CHECK(rr_file_open(path, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_size(&f, size) == RR_OK && *size <= cap);
	CHECK(rr_file_pread(&f, buf, (size_t) *size, 0, &n) == RR_OK && n == *size);
	rr_file_close(&f);
	return 0;
}

static int put_bytes(const char *path, const uint8_t *buf, size_t len)
{
	rr_file_t f = {.fd = -1};

	(void) rr_file_unlink(path);
	CHECK(rr_file_open(path, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, buf, len, 0) == RR_OK);
	rr_file_close(&f);
	return 0;
}

static int segment_size(const char *path, uint64_t *size)
{
	rr_file_t f = {.fd = -1};

	CHECK(rr_file_open(path, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_size(&f, size) == RR_OK);
	rr_file_close(&f);
	return 0;
}

static int test_build_and_find(const uint8_t *k)
{
	char seg[256];
	char idx[256];
	uint64_t size = 0;
	rr_seqindex_t *ix = NULL;
	rr_seqindex_entry_t e;
	rr_seqindex_entry_t prev;

	clean();
	CHECK(write_segment(k, 0, seg, sizeof(seg)) == 0);
	CHECK(rr_seqindex_path(DIR_NAME, 0, 0, idx, sizeof(idx)) == RR_OK);
	CHECK(rr_seqindex_build(seg, idx) == RR_OK);
	CHECK(segment_size(seg, &size) == 0);
	CHECK(rr_seqindex_open(idx, 0, 0, size, &ix) == RR_OK);

	size_t n = rr_seqindex_count(ix);

	CHECK(n > 4 && n < MESSAGES / 4u);

	/* The first entry is the first block. Later ones are at least the spacing apart. */
	CHECK(rr_seqindex_find_seq(ix, 1, &e) && e.base_seq == 1 && e.pos == 128 && e.base_offset == 0);
	CHECK(e.base_ts_us == ts_of(1));
	CHECK(rr_seqindex_find_seq(ix, 0, &e) && e.base_seq == 1);
	prev = e;

	for (uint64_t s = 2; s <= MESSAGES; s++) {
		CHECK(rr_seqindex_find_seq(ix, s, &e));
		CHECK(e.base_seq <= s && e.base_offset == e.base_seq - 1u);

		if (e.base_seq != prev.base_seq) {
			CHECK(e.pos - prev.pos >= RR_SEQINDEX_SPACING_BYTES);
			CHECK(e.base_ts_us == ts_of(e.base_seq));
			prev = e;
		}
	}

	CHECK(rr_seqindex_find_seq(ix, MESSAGES, &e) && e.base_seq == prev.base_seq);
	CHECK(rr_seqindex_find_seq(ix, 1000000, &e) && e.base_seq == prev.base_seq);

	/* A time: the entry starts before it, and the next entry does not. */
	CHECK(!rr_seqindex_find_time(ix, ts_of(1), &e));
	CHECK(rr_seqindex_find_time(ix, ts_of(1) + 1u, &e) && e.base_seq == 1);
	CHECK(rr_seqindex_find_time(ix, ts_of(MESSAGES) + 1000000u, &e) && e.base_seq == prev.base_seq);

	for (uint64_t s = 2; s <= MESSAGES; s++) {
		CHECK(rr_seqindex_find_time(ix, ts_of(s), &e));
		CHECK(e.base_ts_us < ts_of(s));

		/* No entry after e has a time below ts_of(s): e is the last one before it. */
		for (uint64_t q = e.base_seq + 1u; q <= MESSAGES; q++) {
			rr_seqindex_entry_t at;

			CHECK(rr_seqindex_find_seq(ix, q, &at));

			if (at.base_seq > e.base_seq) {
				CHECK(at.base_ts_us >= ts_of(s));
				break;
			}
		}
	}

	rr_seqindex_close(ix);
	return 0;
}

static int test_refusals(void)
{
	char seg[256];
	char idx[256];
	static uint8_t buf[8192];
	uint64_t size = 0;
	uint64_t len = 0;
	rr_seqindex_t *ix = NULL;

	clean();
	CHECK(write_segment(NULL, 0, seg, sizeof(seg)) == 0);
	CHECK(rr_seqindex_path(DIR_NAME, 0, 0, idx, sizeof(idx)) == RR_OK);
	CHECK(rr_seqindex_open(idx, 0, 0, 1, &ix) == RR_ERR_NOT_FOUND);
	CHECK(rr_seqindex_build(seg, idx) == RR_OK);
	CHECK(segment_size(seg, &size) == 0);
	CHECK(rr_seqindex_open(idx, 0, 0, size, &ix) == RR_OK);
	rr_seqindex_close(ix);
	CHECK(file_bytes(idx, buf, sizeof(buf), &len) == 0);

	/* A file that is not the one the index was made for. */
	CHECK(rr_seqindex_open(idx, 0, 0, size + 1u, &ix) == RR_ERR_CORRUPT);
	CHECK(rr_seqindex_open(idx, 1, 0, size, &ix) == RR_ERR_CORRUPT);
	CHECK(rr_seqindex_open(idx, 0, 1000, size, &ix) == RR_ERR_CORRUPT);

	/* Every flipped byte and every cut is refused. */
	for (uint64_t i = 0; i < len; i++) {
		buf[i] ^= 0x40u;
		CHECK(put_bytes(idx, buf, (size_t) len) == 0);
		CHECK(rr_seqindex_open(idx, 0, 0, size, &ix) != RR_OK);
		buf[i] ^= 0x40u;
	}

	for (uint64_t cut = 0; cut < len; cut += 7) {
		CHECK(put_bytes(idx, buf, (size_t) cut) == 0);
		CHECK(rr_seqindex_open(idx, 0, 0, size, &ix) != RR_OK);
	}

	CHECK(put_bytes(idx, buf, (size_t) len) == 0);
	CHECK(rr_seqindex_open(idx, 0, 0, size, &ix) == RR_OK);
	rr_seqindex_close(ix);

	/* An index is not a segment. */
	CHECK(rr_seqindex_build(idx, seg) != RR_OK);
	CHECK(rr_seqindex_build(DIR_NAME "/none.prt", idx) == RR_ERR_NOT_FOUND);
	return 0;
}

/* A file with a header and no block gets an index with no entries. */
static int test_no_blocks(void)
{
	char seg[256];
	char idx[256];
	rr_segment_config_t cfg = {0};
	rr_segment_t *s = NULL;
	char pdir[256];
	uint64_t size = 0;
	rr_seqindex_t *ix = NULL;
	rr_seqindex_entry_t e;

	clean();
	CHECK(rr_segment_part_dir(DIR_NAME, 0, pdir, sizeof(pdir)) == RR_OK);
	CHECK(rr_dir_create_all(pdir) == RR_OK);
	CHECK(rr_segment_file_path(DIR_NAME, 0, 0, seg, sizeof(seg)) == RR_OK);
	CHECK(rr_seqindex_path(DIR_NAME, 0, 0, idx, sizeof(idx)) == RR_OK);
	cfg.path = seg;
	cfg.group_id = 1;
	cfg.partition_map_version = 1;
	CHECK(rr_segment_create(&cfg, &s) == RR_OK);
	rr_segment_close(s);
	CHECK(rr_seqindex_build(seg, idx) == RR_OK);
	CHECK(segment_size(seg, &size) == 0);
	CHECK(rr_seqindex_open(idx, 0, 0, size, &ix) == RR_OK);
	CHECK(rr_seqindex_count(ix) == 0);
	CHECK(!rr_seqindex_find_seq(ix, 1, &e) && !rr_seqindex_find_time(ix, 5, &e));
	rr_seqindex_close(ix);
	return 0;
}

int main(void)
{
	CHECK(rr_dir_create_all("testdata") == RR_OK);
	CHECK(test_build_and_find(NULL) == 0);
	CHECK(test_build_and_find(kek) == 0);
	CHECK(test_refusals() == 0);
	CHECK(test_no_blocks() == 0);
	clean();
	printf("seqindex: ok\n");
	return 0;
}
