/* SPDX-License-Identifier: AGPL-3.0-only */

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>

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
#define CHECK_PATH DIR_NAME "/check.sqx"
#define KEPT_BLOCK_BYTES 8192u
#define LARGE_VALUE_BYTES 70000u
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

	(void) rr_file_unlink(CHECK_PATH);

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

static uint8_t large_value[LARGE_VALUE_BYTES];
static uint8_t kept_bytes[64u * 1024u];
static uint8_t built_bytes[64u * 1024u];

static int create_kept(const uint8_t *k, char *path, size_t cap, rr_segment_t **seg)
{
	char pdir[256];
	rr_segment_config_t cfg = {0};

	CHECK(rr_segment_part_dir(DIR_NAME, 0, pdir, sizeof(pdir)) == RR_OK);
	CHECK(rr_dir_create_all(pdir) == RR_OK);
	CHECK(rr_segment_file_path(DIR_NAME, 0, 0, path, cap) == RR_OK);
	cfg.path = path;
	cfg.group_id = 1;
	cfg.partition_map_version = 1;
	cfg.topic_id = 7;
	cfg.block_bytes = KEPT_BLOCK_BYTES;
	cfg.kek = k;
	CHECK(rr_segment_create(&cfg, seg) == RR_OK);
	return 0;
}

/* Messages from..to of sizes 1 to 20,000 bytes in batches of 1 to 13: full, partial, large blocks.
 */
static int append_mixed(rr_segment_t *seg, uint64_t from, uint64_t to)
{
	rr_message_view_t m[13];
	uint64_t seq = from;

	while (seq <= to) {
		size_t n = 0;
		size_t want = (size_t) (seq % 13u) + 1u;
		rr_offset_t last;

		while (n < want && seq <= to) {
			memset(&m[n], 0, sizeof(m[n]));
			m[n].topic_seq = seq;
			m[n].commit_ts_us = ts_of(seq);
			m[n].key = "k";
			m[n].key_len = 1;
			m[n].value = large_value;
			m[n].value_len = (uint32_t) ((seq * 7919u) % 20000u + 1u);
			n++;
			seq++;
		}

		CHECK(rr_segment_append_batch(seg, segment_buf, m, n, &last) == RR_OK);
	}

	return 0;
}

/* The index written from the kept entries has the bytes of the one built from the file. */
static int kept_same_as_built(const rr_segment_t *seg, const char *seg_path, size_t *entries)
{
	char idx[256];
	uint64_t kept_len = 0;
	uint64_t built_len = 0;
	uint64_t size = 0;
	rr_seqindex_t *ix = NULL;

	CHECK(rr_seqindex_path(DIR_NAME, 0, 0, idx, sizeof(idx)) == RR_OK);
	CHECK(rr_segment_seqindex_write(seg, idx) == RR_OK);
	CHECK(file_bytes(idx, kept_bytes, sizeof(kept_bytes), &kept_len) == 0);
	CHECK(rr_seqindex_build(seg_path, CHECK_PATH) == RR_OK);
	CHECK(file_bytes(CHECK_PATH, built_bytes, sizeof(built_bytes), &built_len) == 0);

	if (kept_len != built_len || memcmp(kept_bytes, built_bytes, (size_t) kept_len) != 0) {
		fprintf(stderr, "kept index: %llu bytes, built index: %llu bytes, they differ\n",
		        (unsigned long long) kept_len, (unsigned long long) built_len);
		return 1;
	}

	CHECK(segment_size(seg_path, &size) == 0 && size == rr_segment_size_bytes(seg));
	CHECK(rr_seqindex_open(idx, 0, 0, size, &ix) == RR_OK);
	*entries = rr_seqindex_count(ix);
	rr_seqindex_close(ix);
	return 0;
}

static int test_kept_matches_built(const uint8_t *k)
{
	char seg[256];
	rr_segment_t *s = NULL;
	size_t entries = 0;

	clean();
	CHECK(create_kept(k, seg, sizeof(seg), &s) == 0);
	CHECK(kept_same_as_built(s, seg, &entries) == 0 && entries == 0);
	CHECK(append_mixed(s, 1, 400) == 0);
	CHECK(rr_segment_sync(s) == RR_OK);
	CHECK(kept_same_as_built(s, seg, &entries) == 0 && entries > 20);
	rr_segment_close(s);
	return 0;
}

/* Past the first allocation of entries: one block of each large message, each an entry. */
static int test_kept_grows(void)
{
	char seg[256];
	rr_segment_t *s = NULL;
	size_t entries = 0;

	clean();
	CHECK(create_kept(NULL, seg, sizeof(seg), &s) == 0);

	for (uint64_t i = 1; i <= 300; i++) {
		rr_message_view_t m = {0};
		rr_offset_t last;

		m.topic_seq = i;
		m.commit_ts_us = ts_of(i);
		m.value = large_value;
		m.value_len = LARGE_VALUE_BYTES;
		CHECK(rr_segment_append_batch(s, segment_buf, &m, 1, &last) == RR_OK);
	}

	CHECK(kept_same_as_built(s, seg, &entries) == 0 && entries == 300);
	rr_segment_close(s);
	return 0;
}

/* A segment opened again, also with a torn last block cut off, keeps every entry of its file. */
static int test_kept_after_open(const uint8_t *k, bool torn)
{
	char seg[256];
	rr_segment_t *s = NULL;
	rr_file_t f = {.fd = -1};
	uint64_t size = 0;
	size_t entries = 0;

	clean();
	CHECK(create_kept(k, seg, sizeof(seg), &s) == 0);
	CHECK(append_mixed(s, 1, 200) == 0);
	CHECK(rr_segment_sync(s) == RR_OK);
	rr_segment_close(s);

	if (torn) {
		CHECK(rr_file_open(seg, RR_FILE_READ | RR_FILE_WRITE, &f) == RR_OK);
		CHECK(rr_file_size(&f, &size) == RR_OK);
		CHECK(rr_file_truncate(&f, size - 10u) == RR_OK);
		rr_file_close(&f);
	}

	CHECK(rr_segment_open(seg, KEPT_BLOCK_BYTES, k, 0, &s) == RR_OK);
	CHECK(!torn || rr_segment_size_bytes(s) < size - 10u);
	CHECK(kept_same_as_built(s, seg, &entries) == 0 && entries > 10);
	CHECK(append_mixed(s, 201, 400) == 0);
	CHECK(rr_segment_sync(s) == RR_OK);
	CHECK(kept_same_as_built(s, seg, &entries) == 0 && entries > 20);
	rr_segment_close(s);
	return 0;
}

/* An entry that cannot be kept, at append or at open, makes the write refuse; the file is fine. */
static int test_kept_lost(void)
{
	char seg[256];
	char idx[256];
	rr_segment_t *s = NULL;
	size_t entries = 0;

	clean();
	CHECK(rr_seqindex_path(DIR_NAME, 0, 0, idx, sizeof(idx)) == RR_OK);
	CHECK(create_kept(NULL, seg, sizeof(seg), &s) == 0);
	rr_mem_set_tag_limit(RR_MEM_INDEX, 1);
	CHECK(append_mixed(s, 1, 100) == 0);
	rr_mem_set_tag_limit(RR_MEM_INDEX, 0);
	CHECK(append_mixed(s, 101, 200) == 0);
	CHECK(rr_segment_seqindex_write(s, idx) == RR_ERR_NOT_FOUND);
	rr_segment_close(s);

	rr_mem_set_tag_limit(RR_MEM_INDEX, 1);
	CHECK(rr_segment_open(seg, KEPT_BLOCK_BYTES, NULL, 0, &s) == RR_OK);
	rr_mem_set_tag_limit(RR_MEM_INDEX, 0);
	CHECK(append_mixed(s, 201, 300) == 0);
	CHECK(rr_segment_seqindex_write(s, idx) == RR_ERR_NOT_FOUND);
	rr_segment_close(s);

	/* A growth that fails drops the entries kept so far. */
	clean();
	CHECK(create_kept(NULL, seg, sizeof(seg), &s) == 0);
	rr_mem_set_tag_limit(RR_MEM_INDEX, 256u * sizeof(rr_seqindex_entry_t) + 64u);

	for (uint64_t i = 1; i <= 300; i++) {
		rr_message_view_t m = {0};
		rr_offset_t last;

		m.topic_seq = i;
		m.commit_ts_us = ts_of(i);
		m.value = large_value;
		m.value_len = LARGE_VALUE_BYTES;
		CHECK(rr_segment_append_batch(s, segment_buf, &m, 1, &last) == RR_OK);
	}

	rr_mem_set_tag_limit(RR_MEM_INDEX, 0);
	CHECK(rr_segment_seqindex_write(s, idx) == RR_ERR_NOT_FOUND);
	rr_segment_close(s);

	/* A new segment keeps its entries again. */
	clean();
	CHECK(create_kept(NULL, seg, sizeof(seg), &s) == 0);
	CHECK(append_mixed(s, 1, 100) == 0);
	CHECK(kept_same_as_built(s, seg, &entries) == 0 && entries > 0);
	rr_segment_close(s);
	return 0;
}

/* A failed write leaves bytes past the last whole block: the kept entries are refused. */
static int test_kept_broken(void)
{
	char seg[256];
	char idx[256];
	rr_segment_t *s = NULL;
	struct rlimit old;
	struct rlimit low;
	rr_message_view_t m = {0};
	rr_offset_t last;
	uint64_t size = 0;
	rr_seqindex_t *ix = NULL;

	clean();
	CHECK(rr_seqindex_path(DIR_NAME, 0, 0, idx, sizeof(idx)) == RR_OK);
	CHECK(create_kept(NULL, seg, sizeof(seg), &s) == 0);
	CHECK(append_mixed(s, 1, 100) == 0);
	CHECK(signal(SIGXFSZ, SIG_IGN) != SIG_ERR);
	CHECK(getrlimit(RLIMIT_FSIZE, &old) == 0);
	low = old;
	low.rlim_cur = (rlim_t) (rr_segment_size_bytes(s) + 1000u);
	CHECK(setrlimit(RLIMIT_FSIZE, &low) == 0);
	m.topic_seq = 101;
	m.commit_ts_us = ts_of(101);
	m.value = large_value;
	m.value_len = LARGE_VALUE_BYTES;

	rr_status_t st = rr_segment_append_batch(s, segment_buf, &m, 1, &last);

	CHECK(setrlimit(RLIMIT_FSIZE, &old) == 0);
	CHECK(st != RR_OK);
	CHECK(segment_size(seg, &size) == 0 && size > rr_segment_size_bytes(s));
	CHECK(rr_segment_seqindex_write(s, idx) == RR_ERR_NOT_FOUND);
	rr_segment_close(s);

	/* The file still gets an index from its whole blocks. */
	CHECK(rr_seqindex_build(seg, idx) == RR_OK);
	CHECK(rr_seqindex_open(idx, 0, 0, size, &ix) == RR_OK && rr_seqindex_count(ix) > 0);
	rr_seqindex_close(ix);
	return 0;
}

/* A crash before or while the index of a sealed file is written: open builds the same bytes. */
static int test_kept_crash_rebuilt(void)
{
	char seg[256];
	char idx[256];
	char next[256];
	char tmp[300];
	rr_segment_t *s = NULL;
	rr_segment_t *s2 = NULL;
	rr_segment_config_t cfg = {0};
	uint64_t kept_len = 0;
	uint64_t len = 0;
	uint32_t built = 0;
	size_t entries = 0;

	clean();
	CHECK(create_kept(kek, seg, sizeof(seg), &s) == 0);
	CHECK(append_mixed(s, 1, 300) == 0);
	CHECK(rr_segment_sync(s) == RR_OK);
	CHECK(kept_same_as_built(s, seg, &entries) == 0 && entries > 0);
	CHECK(rr_seqindex_path(DIR_NAME, 0, 0, idx, sizeof(idx)) == RR_OK);
	CHECK(file_bytes(idx, kept_bytes, sizeof(kept_bytes), &kept_len) == 0);
	CHECK(rr_segment_file_path(DIR_NAME, 0, rr_segment_next_offset(s), next, sizeof(next)) ==
	      RR_OK);
	cfg.path = next;
	cfg.group_id = 1;
	cfg.base_offset = rr_segment_next_offset(s);
	cfg.partition_map_version = 1;
	cfg.topic_id = 7;
	cfg.kek = kek;
	CHECK(rr_segment_create(&cfg, &s2) == RR_OK);
	rr_segment_close(s2);
	rr_segment_close(s);
	snprintf(tmp, sizeof(tmp), "%s.tmp", idx);

	for (int point = 0; point < 2; point++) {
		CHECK(rr_file_unlink(idx) == RR_OK);

		if (point == 1) {
			CHECK(put_bytes(tmp, kept_bytes, (size_t) kept_len / 2u) == 0);
		}

		CHECK(rr_segment_seal_indexes(DIR_NAME, 0, &built) == RR_OK && built == 1);
		CHECK(file_bytes(idx, built_bytes, sizeof(built_bytes), &len) == 0);
		CHECK(len == kept_len && memcmp(kept_bytes, built_bytes, (size_t) len) == 0);
	}

	(void) rr_file_unlink(tmp);
	(void) rr_file_unlink(next);
	return 0;
}

int main(void)
{
	CHECK(rr_dir_create_all("testdata") == RR_OK);
	CHECK(test_build_and_find(NULL) == 0);
	CHECK(test_build_and_find(kek) == 0);
	CHECK(test_refusals() == 0);
	CHECK(test_no_blocks() == 0);
	CHECK(test_kept_matches_built(NULL) == 0);
	CHECK(test_kept_matches_built(kek) == 0);
	CHECK(test_kept_grows() == 0);
	CHECK(test_kept_after_open(NULL, false) == 0);
	CHECK(test_kept_after_open(kek, false) == 0);
	CHECK(test_kept_after_open(NULL, true) == 0);
	CHECK(test_kept_after_open(kek, true) == 0);
	CHECK(test_kept_lost() == 0);
	CHECK(test_kept_broken() == 0);
	CHECK(test_kept_crash_rebuilt() == 0);
	clean();
	printf("seqindex: ok\n");
	return 0;
}
