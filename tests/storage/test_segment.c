/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/crypto/crypto.h"
#include "ratchet/format/hdrblock.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/segment.h"
#include "ratchet/storage/storage_test.h"

static uint8_t segment_buf[RR_SEGMENT_BUF_BYTES];

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define PATH "test_segment.tmp"
#define BASE 1000u
#define MAXN 32
#define SMALL_BLOCK 4096u

typedef struct fixture {
	rr_message_view_t v[MAXN];
	char key[MAXN][16];
	uint8_t val[MAXN][320];
	uint8_t hdr[MAXN][80];
} fixture_t;

static fixture_t fx;
static fixture_t expect_fx;
static uint8_t orig[1 << 16];
static uint8_t kek_a[RR_KEY_BYTES];
static uint8_t kek_b[RR_KEY_BYTES];

static void fill(fixture_t *f, int slot, int g)
{
	rr_message_view_t *m = &f->v[slot];

	memset(m, 0, sizeof(*m));
	m->topic_seq = 100u + (uint64_t) g * 2u;
	m->commit_ts_us = 5000000u + (uint64_t) g * 10u;
	m->payload_tag = (uint32_t) (g % 5);
	memset(m->idem_key, (g % 250) + 1, RR_IDEM_KEY_BYTES);
	snprintf(f->key[slot], sizeof(f->key[slot]), "k%05d", g);
	m->key = f->key[slot];
	m->key_len = (uint32_t) strlen(f->key[slot]);

	uint32_t len = (uint32_t) ((g * 37) % 300);

	for (uint32_t j = 0; j < len; j++) {
		f->val[slot][j] = (uint8_t) ((g * 31 + (int) j) & 0xFF);
	}

	m->value = f->val[slot];
	m->value_len = len;

	if (g % 3 == 0) {
		uint8_t tv[8];
		size_t n;

		memset(tv, g, sizeof(tv));

		rr_header_t h = {"trace", 5, tv, 8};

		if (rr_hdrblock_encode(&h, 1, f->hdr[slot], sizeof(f->hdr[slot]), &n) == RR_OK) {
			m->hdr_block = f->hdr[slot];
			m->hdr_block_len = (uint32_t) n;
		}
	}
}

static int append_range(rr_segment_t *seg, int first, int n)
{
	for (int i = 0; i < n; i++) {
		fill(&fx, i, first + i);
	}

	rr_offset_t last = 0;

	CHECK(rr_segment_append_batch(seg, segment_buf, fx.v, (size_t) n, &last) == RR_OK);
	CHECK(last == BASE + (rr_offset_t) (first + n - 1));
	return 0;
}

static int verify(const char *path, const uint8_t *kek, int expect_n, int *blocks)
{
	rr_segment_reader_t *r;
	int g = 0;
	int nb = 0;

	CHECK(rr_segment_reader_open(path, kek, &r) == RR_OK);

	for (;;) {
		rr_block_view_t bv;
		bool got;
		size_t pos = 0;

		CHECK(rr_segment_reader_next(r, &bv, &got) == RR_OK);

		if (!got) {
			break;
		}

		nb++;

		for (uint32_t i = 0; i < bv.hdr.record_count; i++, g++) {
			rr_record_t rec;
			size_t used;

			CHECK(rr_record_decode(bv.records + pos, bv.records_len - pos, &rec, &used) == RR_OK);
			pos += used;
			fill(&expect_fx, 0, g);

			const rr_message_view_t *e = &expect_fx.v[0];

			CHECK(bv.hdr.base_offset + rec.offset_delta == BASE + (uint64_t) g);
			CHECK(bv.hdr.base_seq + rec.seq_delta == e->topic_seq);
			CHECK(bv.hdr.base_ts_us + rec.ts_delta_us == e->commit_ts_us);
			CHECK(rec.payload_tag == e->payload_tag);
			CHECK(memcmp(rec.idem_key, e->idem_key, RR_IDEM_KEY_BYTES) == 0);
			CHECK(rec.key_len == e->key_len && memcmp(rec.key, e->key, e->key_len) == 0);
			CHECK(rec.value_len == e->value_len && memcmp(rec.value, e->value, e->value_len) == 0);

			if (e->hdr_block != NULL) {
				CHECK(rec.hdr_block_len == e->hdr_block_len);
				CHECK(memcmp(rec.hdr_block, e->hdr_block, e->hdr_block_len) == 0);
			} else {
				CHECK(rec.hdr_block_len == 2 && rec.hdr_block[0] == 0 && rec.hdr_block[1] == 0);
			}
		}

		CHECK(pos == bv.records_len);
	}

	CHECK(g == expect_n);
	rr_segment_reader_close(r);

	if (blocks != NULL) {
		*blocks = nb;
	}

	return 0;
}

static int make_segment(const uint8_t *kek, uint32_t block_bytes, rr_segment_t **out)
{
	rr_file_unlink(PATH);

	rr_segment_config_t cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.path = PATH;
	cfg.group_id = 1;
	cfg.segment_id = 77;
	cfg.base_offset = BASE;
	cfg.partition_map_version = 1;
	cfg.topic_id = 9;
	cfg.block_bytes = block_bytes;
	cfg.kek = kek;
	CHECK(rr_segment_create(&cfg, out) == RR_OK);
	return 0;
}

static int test_roundtrip(const uint8_t *kek)
{
	rr_segment_t *seg;
	int blocks = 0;

	CHECK(make_segment(kek, SMALL_BLOCK, &seg) == 0);
	CHECK(rr_segment_next_offset(seg) == BASE && rr_segment_size_bytes(seg) == 128);
	CHECK(rr_segment_topic_id(seg) == 9);
	CHECK(append_range(seg, 0, 10) == 0);
	CHECK(append_range(seg, 10, 20) == 0);
	CHECK(append_range(seg, 30, 2) == 0);
	CHECK(rr_segment_next_offset(seg) == BASE + 32);
	CHECK(rr_segment_sync(seg) == RR_OK);
	rr_segment_close(seg);
	CHECK(verify(PATH, kek, 32, &blocks) == 0 && blocks >= 3);

	CHECK(rr_segment_open(PATH, SMALL_BLOCK, kek, 0, &seg) == RR_OK);
	CHECK(rr_segment_next_offset(seg) == BASE + 32 && rr_segment_topic_id(seg) == 9);
	CHECK(append_range(seg, 32, 10) == 0);
	CHECK(rr_segment_sync(seg) == RR_OK);
	rr_segment_close(seg);
	CHECK(verify(PATH, kek, 42, NULL) == 0);

	CHECK(rr_file_unlink(PATH) == RR_OK);
	return 0;
}

/* Writeback covers what was appended; a sync covers it too; neither changes the data. */
static int test_writeback(void)
{
	rr_segment_t *seg;

	CHECK(make_segment(NULL, SMALL_BLOCK, &seg) == 0);
	CHECK(append_range(seg, 0, 10) == 0);
	CHECK(rr_segment_writeback_pending(seg) == rr_segment_size_bytes(seg));
	CHECK(rr_segment_writeback(seg) == RR_OK && rr_segment_writeback_pending(seg) == 0);
	CHECK(rr_segment_writeback(seg) == RR_OK && rr_segment_writeback_pending(seg) == 0);

	uint64_t before = rr_segment_size_bytes(seg);

	CHECK(append_range(seg, 10, 5) == 0);
	CHECK(rr_segment_writeback_pending(seg) == rr_segment_size_bytes(seg) - before);
	CHECK(rr_segment_sync(seg) == RR_OK && rr_segment_writeback_pending(seg) == 0);
	CHECK(append_range(seg, 15, 5) == 0 && rr_segment_writeback(seg) == RR_OK);
	rr_segment_close(seg);
	CHECK(verify(PATH, NULL, 20, NULL) == 0);

	CHECK(rr_segment_open(PATH, SMALL_BLOCK, NULL, 0, &seg) == RR_OK);
	CHECK(rr_segment_writeback_pending(seg) == 0);
	rr_segment_close(seg);
	CHECK(rr_file_unlink(PATH) == RR_OK);
	return 0;
}

static int contains(const uint8_t *buf, size_t len, const char *needle, size_t n)
{
	for (size_t i = 0; i + n <= len; i++) {
		if (memcmp(buf + i, needle, n) == 0) {
			return 1;
		}
	}

	return 0;
}

static int load_file(size_t *len)
{
	rr_file_t f;
	uint64_t size;

	CHECK(rr_file_open(PATH, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_size(&f, &size) == RR_OK && size <= sizeof(orig));
	CHECK(rr_file_pread(&f, orig, (size_t) size, 0, len) == RR_OK && *len == size);
	rr_file_close(&f);
	return 0;
}

static int store_file(const uint8_t *bytes, size_t len)
{
	rr_file_t f;

	rr_file_unlink(PATH);
	CHECK(rr_file_open(PATH, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, bytes, len, 0) == RR_OK);
	rr_file_close(&f);
	return 0;
}

static int test_no_plaintext_leak(const uint8_t *kek)
{
	static const char marker[] = "SECRET-MARKER-XYZ";
	rr_segment_t *seg;
	rr_message_view_t m;
	rr_offset_t last;
	size_t len;

	CHECK(make_segment(kek, SMALL_BLOCK, &seg) == 0);
	memset(&m, 0, sizeof(m));
	m.topic_seq = 1;
	m.commit_ts_us = 1;
	memset(m.idem_key, 1, sizeof(m.idem_key));
	m.key = "SECRET-KEY-ABC";
	m.key_len = 14;
	m.value = marker;
	m.value_len = (uint32_t) strlen(marker);
	CHECK(rr_segment_append_batch(seg, segment_buf, &m, 1, &last) == RR_OK);
	rr_segment_close(seg);
	CHECK(load_file(&len) == 0);
	CHECK(contains(orig, len, marker, strlen(marker)) == (kek == NULL));
	CHECK(contains(orig, len, "SECRET-KEY-ABC", 14) == (kek == NULL));
	CHECK(rr_file_unlink(PATH) == RR_OK);
	return 0;
}

static int build_three(const uint8_t *kek, size_t sizes[4])
{
	rr_segment_t *seg;

	CHECK(make_segment(kek, SMALL_BLOCK, &seg) == 0);
	sizes[0] = (size_t) rr_segment_size_bytes(seg);

	for (int k = 0; k < 3; k++) {
		CHECK(append_range(seg, 5 * k, 5) == 0);
		sizes[k + 1] = (size_t) rr_segment_size_bytes(seg);
	}

	CHECK(rr_segment_sync(seg) == RR_OK);
	rr_segment_close(seg);
	return 0;
}

static int test_torn_tail(const uint8_t *kek)
{
	size_t sizes[4];
	size_t len;

	CHECK(build_three(kek, sizes) == 0);
	CHECK(load_file(&len) == 0 && len == sizes[3]);

	for (size_t cut = sizes[2]; cut < sizes[3]; cut++) {
		rr_segment_t *seg;

		CHECK(store_file(orig, cut) == 0);
		CHECK(rr_segment_open(PATH, SMALL_BLOCK, kek, 0, &seg) == RR_OK);
		CHECK(rr_segment_next_offset(seg) == BASE + 10);
		CHECK(rr_segment_size_bytes(seg) == sizes[2]);
		CHECK(append_range(seg, 10, 1) == 0);
		rr_segment_close(seg);
		CHECK(verify(PATH, kek, 11, NULL) == 0);
	}

	/* A cut inside an earlier block with a later block removed too. */
	for (size_t cut = sizes[0]; cut < sizes[1]; cut += 7) {
		rr_segment_t *seg;

		CHECK(store_file(orig, cut) == 0);
		CHECK(rr_segment_open(PATH, SMALL_BLOCK, kek, 0, &seg) == RR_OK);
		CHECK(rr_segment_next_offset(seg) == BASE && rr_segment_size_bytes(seg) == sizes[0]);
		rr_segment_close(seg);
	}

	CHECK(rr_file_unlink(PATH) == RR_OK);
	return 0;
}

static int test_damage(const uint8_t *kek)
{
	size_t sizes[4];
	size_t len;
	rr_segment_t *seg;

	CHECK(build_three(kek, sizes) == 0);
	CHECK(load_file(&len) == 0);

	/* Damage inside the middle block, with a block after it, is not a torn tail. */
	orig[sizes[0] + 60] ^= 0x10;
	CHECK(store_file(orig, len) == 0);
	CHECK(rr_segment_open(PATH, SMALL_BLOCK, kek, 0, &seg) == RR_ERR_CORRUPT);
	orig[sizes[0] + 60] ^= 0x10;

	/* Damage inside the last block is treated as a torn write. */
	orig[sizes[2] + 60] ^= 0x10;
	CHECK(store_file(orig, len) == 0);
	CHECK(rr_segment_open(PATH, SMALL_BLOCK, kek, 0, &seg) == RR_OK);
	CHECK(rr_segment_next_offset(seg) == BASE + 10 && rr_segment_size_bytes(seg) == sizes[2]);
	rr_segment_close(seg);
	orig[sizes[2] + 60] ^= 0x10;

	/* The strict reader refuses the damaged last block. */
	orig[sizes[2] + 60] ^= 0x10;
	CHECK(store_file(orig, len) == 0);

	rr_segment_reader_t *r;
	rr_block_view_t bv;
	bool got;

	CHECK(rr_segment_reader_open(PATH, kek, &r) == RR_OK);
	CHECK(rr_segment_reader_next(r, &bv, &got) == RR_OK && got);
	CHECK(rr_segment_reader_next(r, &bv, &got) == RR_OK && got);
	CHECK(rr_segment_reader_next(r, &bv, &got) == RR_ERR_CORRUPT);
	rr_segment_reader_close(r);
	orig[sizes[2] + 60] ^= 0x10;

	/* Damage in the file header. */
	orig[20] ^= 0x01;
	CHECK(store_file(orig, len) == 0);
	CHECK(rr_segment_open(PATH, SMALL_BLOCK, kek, 0, &seg) == RR_ERR_CORRUPT);
	CHECK(rr_file_unlink(PATH) == RR_OK);
	return 0;
}

static uint8_t kept[sizeof(orig)];

/* A damaged or cut last block that starts below synced_next stays as it is. */
static int test_synced_damage(const uint8_t *kek)
{
	size_t sizes[4];
	size_t len;
	size_t now;
	rr_segment_t *seg;

	CHECK(build_three(kek, sizes) == 0);
	CHECK(load_file(&len) == 0);
	CHECK(rr_segment_open(PATH, SMALL_BLOCK, kek, BASE + 15, &seg) == RR_OK);
	CHECK(rr_segment_next_offset(seg) == BASE + 15);
	rr_segment_close(seg);

	for (int kind = 0; kind < 2; kind++) {
		size_t flen = kind == 0 ? len : sizes[3] - 1;

		CHECK(load_file(&now) == 0);

		if (kind == 0) {
			orig[sizes[2] + 60] ^= 0x10;
		}

		CHECK(store_file(orig, flen) == 0);
		memcpy(kept, orig, flen);
		CHECK(rr_segment_open(PATH, SMALL_BLOCK, kek, BASE + 11, &seg) == RR_ERR_CORRUPT);
		CHECK(load_file(&now) == 0 && now == flen && memcmp(orig, kept, flen) == 0);
		CHECK(rr_segment_open(PATH, SMALL_BLOCK, kek, BASE + 10, &seg) == RR_OK);
		CHECK(rr_segment_next_offset(seg) == BASE + 10 && rr_segment_size_bytes(seg) == sizes[2]);
		CHECK(append_range(seg, 10, 5) == 0 && rr_segment_sync(seg) == RR_OK);
		rr_segment_close(seg);
	}

	CHECK(rr_file_unlink(PATH) == RR_OK);
	return 0;
}

#ifdef RR_TEST_HOOKS
static uint8_t before[sizeof(orig)];

/* An OpenSSL failure while a block is opened fails the open and changes no byte of the file. */
static int test_openssl_failure(const uint8_t *kek)
{
	size_t sizes[4];
	size_t len;
	size_t before_len;
	rr_segment_t *seg;

	CHECK(build_three(kek, sizes) == 0);
	CHECK(load_file(&before_len) == 0);
	memcpy(before, orig, before_len);

	for (unsigned nth = 3; nth >= 2; nth--) {
		rr_storage_test_fail_block_open(nth);
		CHECK(rr_segment_open(PATH, SMALL_BLOCK, kek, 0, &seg) == RR_ERR_CRYPTO);
		rr_storage_test_fail_block_open(0);
		CHECK(load_file(&len) == 0 && len == before_len && memcmp(orig, before, len) == 0);
	}

	CHECK(rr_segment_open(PATH, SMALL_BLOCK, kek, 0, &seg) == RR_OK);
	CHECK(rr_segment_next_offset(seg) == BASE + 15 && rr_segment_size_bytes(seg) == sizes[3]);
	rr_segment_close(seg);
	CHECK(rr_file_unlink(PATH) == RR_OK);
	return 0;
}

/* Append messages first .. first + n and give the status. */
static rr_status_t append_status(rr_segment_t *seg, int first, int n)
{
	for (int i = 0; i < n; i++) {
		fill(&fx, i, first + i);
	}

	rr_offset_t last = 0;

	return rr_segment_append_batch(seg, segment_buf, fx.v, (size_t) n, &last);
}

/* A full disk in the middle of a batch leaves the segment and its file as they were. */
static int test_full_disk(const uint8_t *kek)
{
	rr_segment_t *seg;
	size_t len = 0;
	int blocks = 0;

	CHECK(make_segment(kek, SMALL_BLOCK, &seg) == 0);
	CHECK(append_range(seg, 0, 10) == 0);
	CHECK(rr_segment_sync(seg) == RR_OK);

	uint64_t size = rr_segment_size_bytes(seg);

	for (unsigned nth = 2; nth >= 1; nth--) {
		rr_storage_test_segment_fail(nth, RR_ERR_NOSPACE);
		CHECK(append_status(seg, 10, 30) == RR_ERR_NOSPACE);
		rr_storage_test_segment_fail(0, RR_OK);
		CHECK(rr_segment_size_bytes(seg) == size && rr_segment_next_offset(seg) == BASE + 10);
		CHECK(load_file(&len) == 0 && len == size);
	}

	CHECK(append_range(seg, 10, 30) == 0);
	CHECK(rr_segment_sync(seg) == RR_OK);
	rr_segment_close(seg);
	CHECK(verify(PATH, kek, 40, &blocks) == 0 && blocks >= 3);
	CHECK(rr_segment_open(PATH, SMALL_BLOCK, kek, 0, &seg) == RR_OK);
	CHECK(rr_segment_next_offset(seg) == BASE + 40);

	/* Any other failure breaks the segment. */
	rr_storage_test_segment_fail(1, RR_ERR_IO);
	CHECK(append_status(seg, 40, 5) == RR_ERR_IO);
	CHECK(append_status(seg, 40, 5) == RR_ERR_IO);
	rr_segment_close(seg);
	CHECK(rr_file_unlink(PATH) == RR_OK);
	return 0;
}

/* A failed fsync breaks the segment: the next one would not prove the data is on disk. */
static int test_failed_sync(const uint8_t *kek)
{
	rr_segment_t *seg;

	CHECK(make_segment(kek, SMALL_BLOCK, &seg) == 0);
	CHECK(append_range(seg, 0, 10) == 0);
	rr_storage_test_segment_fail(1, RR_ERR_NOSPACE);
	CHECK(rr_segment_sync(seg) == RR_ERR_IO);
	CHECK(rr_segment_sync(seg) == RR_ERR_IO);
	CHECK(append_status(seg, 10, 5) == RR_ERR_IO);
	rr_segment_close(seg);
	CHECK(rr_file_unlink(PATH) == RR_OK);
	return 0;
}
#endif

static int test_keys(void)
{
	rr_segment_t *seg;
	size_t sizes[4];

	CHECK(build_three(kek_a, sizes) == 0);
	CHECK(rr_segment_open(PATH, SMALL_BLOCK, kek_b, 0, &seg) == RR_ERR_CRYPTO);
	CHECK(rr_segment_open(PATH, SMALL_BLOCK, NULL, 0, &seg) == RR_ERR_INVALID);
	CHECK(rr_file_unlink(PATH) == RR_OK);

	CHECK(build_three(NULL, sizes) == 0);
	CHECK(rr_segment_open(PATH, SMALL_BLOCK, kek_a, 0, &seg) == RR_ERR_INVALID);
	CHECK(rr_file_unlink(PATH) == RR_OK);
	return 0;
}

static int test_invalid_appends(void)
{
	rr_segment_t *seg;
	rr_offset_t last = 0;
	rr_segment_config_t cfg;

	CHECK(make_segment(NULL, SMALL_BLOCK, &seg) == 0);

	for (int i = 0; i < 3; i++) {
		fill(&fx, i, i);
	}

	CHECK(rr_segment_append_batch(seg, segment_buf, fx.v, 0, &last) == RR_ERR_INVALID);

	/* The third message repeats a topic sequence: the first two are kept. */
	fx.v[2].topic_seq = fx.v[1].topic_seq;
	CHECK(rr_segment_append_batch(seg, segment_buf, fx.v, 3, &last) == RR_ERR_INVALID);
	CHECK(rr_segment_next_offset(seg) == BASE + 2);

	/* A commit time that goes back. */
	fill(&fx, 0, 5);
	fx.v[0].commit_ts_us = 1;
	CHECK(rr_segment_append_batch(seg, segment_buf, fx.v, 1, &last) == RR_ERR_INVALID);

	/* A message above the hard maximum. */
	static uint8_t big[RR_MESSAGE_HARD_MAX_BYTES + 1u];

	fill(&fx, 0, 6);
	fx.v[0].key_len = 0;
	fx.v[0].value = big;
	fx.v[0].value_len = sizeof(big);
	CHECK(rr_segment_append_batch(seg, segment_buf, fx.v, 1, &last) == RR_ERR_INVALID);

	/* A bad header block. */
	fill(&fx, 0, 7);
	fx.v[0].hdr_block = (const uint8_t *) "\x05\x00";
	fx.v[0].hdr_block_len = 2;
	CHECK(rr_segment_append_batch(seg, segment_buf, fx.v, 1, &last) == RR_ERR_INVALID);
	CHECK(rr_segment_next_offset(seg) == BASE + 2);

	fill(&fx, 0, 8);
	CHECK(rr_segment_append_batch(seg, segment_buf, fx.v, 1, &last) == RR_OK && last == BASE + 2);
	CHECK(rr_segment_sync(seg) == RR_OK);

	rr_segment_t *dup;

	memset(&cfg, 0, sizeof(cfg));
	cfg.path = PATH;
	CHECK(rr_segment_create(&cfg, &dup) == RR_ERR_IO);
	rr_segment_close(seg);
	CHECK(rr_segment_open(PATH, SMALL_BLOCK, NULL, 0, &seg) == RR_OK);
	CHECK(rr_segment_next_offset(seg) == BASE + 3);
	rr_segment_close(seg);

	cfg.block_bytes = 1024;
	cfg.path = "test_segment_small.tmp";
	CHECK(rr_segment_create(&cfg, &dup) == RR_ERR_INVALID);
	CHECK(rr_file_unlink(PATH) == RR_OK);
	return 0;
}

static int test_large_message(const uint8_t *kek)
{
	static uint8_t big[900 * 1024];
	rr_segment_t *seg;
	rr_message_view_t m;
	rr_offset_t last;

	for (size_t i = 0; i < sizeof(big); i++) {
		big[i] = (uint8_t) (i * 7);
	}

	CHECK(make_segment(kek, 1024u * 1024u, &seg) == 0);
	memset(&m, 0, sizeof(m));
	m.topic_seq = 1;
	m.commit_ts_us = 1;
	memset(m.idem_key, 3, sizeof(m.idem_key));
	m.value = big;
	m.value_len = sizeof(big);
	CHECK(rr_segment_append_batch(seg, segment_buf, &m, 1, &last) == RR_OK && last == BASE);
	m.topic_seq = 2;
	CHECK(rr_segment_append_batch(seg, segment_buf, &m, 1, &last) == RR_OK && last == BASE + 1);
	rr_segment_close(seg);

	rr_segment_reader_t *r;
	int blocks = 0;

	CHECK(rr_segment_reader_open(PATH, kek, &r) == RR_OK);

	for (;;) {
		rr_block_view_t bv;
		rr_record_t rec;
		size_t used;
		bool got;

		CHECK(rr_segment_reader_next(r, &bv, &got) == RR_OK);

		if (!got) {
			break;
		}

		blocks++;
		CHECK(rr_record_decode(bv.records, bv.records_len, &rec, &used) == RR_OK);
		CHECK(rec.value_len == sizeof(big) && memcmp(rec.value, big, sizeof(big)) == 0);
	}

	CHECK(blocks == 2);
	rr_segment_reader_close(r);
	CHECK(rr_file_unlink(PATH) == RR_OK);
	return 0;
}

/* A message above the block size gets its own block, up to the largest message and headers. */
static int test_own_block(const uint8_t *kek)
{
	static uint8_t big[RR_MESSAGE_HARD_MAX_BYTES];
	static uint8_t hdr[RR_HDRBLOCK_MAX_BYTES];
	static const uint32_t counts[3] = {1, 1, 2};
	char value[RR_HDR_VALUE_MAX];
	char names[RR_HDR_CLIENT_COUNT_MAX][RR_HDR_NAME_MAX];
	rr_header_t h[RR_HDR_CLIENT_COUNT_MAX];
	rr_segment_t *seg;
	rr_segment_reader_t *r;
	rr_offset_t last;
	size_t len;

	memset(big, 'b', sizeof(big));
	memset(value, 'v', sizeof(value));

	for (size_t i = 0; i < RR_HDR_CLIENT_COUNT_MAX; i++) {
		memset(names[i], (int) ('a' + i), sizeof(names[i]));
		h[i] = (rr_header_t) {names[i], RR_HDR_NAME_MAX, (const uint8_t *) value, RR_HDR_VALUE_MAX};
	}

	CHECK(rr_hdrblock_encode(h, RR_HDR_CLIENT_COUNT_MAX, hdr, sizeof(hdr), &len) == RR_OK);
	CHECK(make_segment(kek, SMALL_BLOCK, &seg) == 0);

	for (int i = 0; i < 4; i++) {
		fill(&fx, i, i);
	}

	fx.v[1].key = NULL;
	fx.v[1].key_len = 0;
	fx.v[1].value = big;
	fx.v[1].value_len = sizeof(big);
	fx.v[1].hdr_block = hdr;
	fx.v[1].hdr_block_len = (uint32_t) len;
	CHECK(rr_segment_append_batch(seg, segment_buf, fx.v, 4, &last) == RR_OK && last == BASE + 3);
	rr_segment_close(seg);
	CHECK(rr_segment_open(PATH, SMALL_BLOCK, kek, 0, &seg) == RR_OK);
	CHECK(rr_segment_next_offset(seg) == BASE + 4);
	rr_segment_close(seg);
	CHECK(rr_segment_reader_open(PATH, kek, &r) == RR_OK);

	for (int i = 0; i < 4; i++) {
		rr_block_view_t bv;
		rr_record_t rec;
		size_t used;
		bool got;

		CHECK(rr_segment_reader_next(r, &bv, &got) == RR_OK && got == (i < 3));

		if (got) {
			CHECK(bv.hdr.record_count == counts[i]);
		}

		if (i == 1) {
			CHECK(rr_record_decode(bv.records, bv.records_len, &rec, &used) == RR_OK);
			CHECK(rec.value_len == sizeof(big) && memcmp(rec.value, big, sizeof(big)) == 0);
		}
	}

	rr_segment_reader_close(r);
	CHECK(rr_file_unlink(PATH) == RR_OK);
	return 0;
}

int main(void)
{
	CHECK(rr_crypto_random(kek_a, sizeof(kek_a)) == RR_OK);
	CHECK(rr_crypto_random(kek_b, sizeof(kek_b)) == RR_OK);

	const uint8_t *modes[2] = {NULL, kek_a};

	for (int i = 0; i < 2; i++) {
		if (test_roundtrip(modes[i]) != 0 || test_no_plaintext_leak(modes[i]) != 0 ||
		    test_torn_tail(modes[i]) != 0 || test_damage(modes[i]) != 0 ||
		    test_synced_damage(modes[i]) != 0 || test_large_message(modes[i]) != 0 ||
		    test_own_block(modes[i]) != 0) {
			return 1;
		}
	}

	if (test_keys() != 0 || test_invalid_appends() != 0 || test_writeback() != 0) {
		return 1;
	}

#ifdef RR_TEST_HOOKS
	if (test_openssl_failure(kek_a) != 0) {
		return 1;
	}

	for (int i = 0; i < 2; i++) {
		if (test_full_disk(modes[i]) != 0 || test_failed_sync(modes[i]) != 0) {
			return 1;
		}
	}
#endif

	puts("segment: ok");
	return 0;
}
