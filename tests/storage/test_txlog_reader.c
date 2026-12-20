/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/macros.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/format/block.h"
#include "ratchet/format/file_header.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/thread.h"
#include "ratchet/storage/txlog.h"
#include "ratchet/storage/txlog_reader.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR_NAME "test_txlog_reader.d"
#define GROUP 7u
#define BATCH_MAX 16
#define TEST_FILE (60u * 1024u)
#define MAX_FIRSTS 256
#define LIVE_ENTRIES 3000u
#define DAMAGE_ROUNDS 300u
/* The largest block body: the entry, its fixed part, the CRC and the tag. */
#define READ_CAP                                                                                   \
	(RR_TXLOG_ENTRY_MAX_BYTES + RR_TXLOG_ENTRY_FIXED_BYTES + RR_BLOCK_CRC_BYTES + RR_AEAD_TAG_BYTES)

static uint8_t kek_a[RR_KEY_BYTES];
static uint8_t kek_b[RR_KEY_BYTES];
static uint8_t store[BATCH_MAX][1024];
static uint8_t big[RR_TXLOG_ENTRY_MAX_BYTES];
static uint8_t rd[READ_CAP];
static rr_txlog_buf_t rbuf;

static uint32_t plen(uint64_t index, uint64_t term)
{
	return (uint32_t) ((index * 131u + term * 7u) % 700u);
}

static uint8_t pbyte(uint64_t index, uint64_t term, uint32_t i)
{
	return (uint8_t) (index * 31u + term * 17u + i);
}

static uint8_t kind_of(uint64_t index)
{
	return (uint8_t) (RR_TXLOG_NOOP + index % 5u);
}

static rr_status_t unlink_visit(const char *name, void *ctx)
{
	char path[256];

	RR_UNUSED(ctx);
	snprintf(path, sizeof(path), "%s/%s", DIR_NAME, name);
	return rr_file_unlink(path);
}

static void clean(void)
{
	if (rr_dir_list(DIR_NAME, unlink_visit, NULL) == RR_OK) {
		rr_status_t st = rr_dir_remove(DIR_NAME);

		RR_UNUSED(st);
	}
}

typedef struct firsts {
	uint64_t v[MAX_FIRSTS];
	size_t n;
} firsts_t;

static rr_status_t firsts_visit(const char *name, void *ctx)
{
	firsts_t *f = ctx;
	char *end = NULL;

	if (strncmp(name, "log-", 4) != 0) {
		return RR_OK;
	}

	unsigned long long v = strtoull(name + 4, &end, 10);

	if (end != name + 4 && strcmp(end, ".bin") == 0 && f->n < MAX_FIRSTS) {
		f->v[f->n++] = v;
	}

	return RR_OK;
}

/* The first indexes of the log files, ascending. */
static void list_firsts(firsts_t *f)
{
	f->n = 0;

	if (rr_dir_list(DIR_NAME, firsts_visit, f) != RR_OK) {
		f->n = 0;
	}

	for (size_t i = 1; i < f->n; i++) {
		for (size_t j = i; j > 0 && f->v[j - 1] > f->v[j]; j--) {
			uint64_t t = f->v[j];

			f->v[j] = f->v[j - 1];
			f->v[j - 1] = t;
		}
	}
}

static void file_path(char *out, size_t cap, uint64_t first)
{
	snprintf(out, cap, "%s/log-%020llu.bin", DIR_NAME, (unsigned long long) first);
}

static int open_log_sized(const uint8_t *kek, uint64_t file_bytes, rr_txlog_t **out)
{
	rr_txlog_config_t cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.dir = DIR_NAME;
	cfg.group_id = GROUP;
	cfg.file_bytes = file_bytes;
	cfg.kek = kek;
	CHECK(rr_txlog_open(&cfg, out) == RR_OK);
	return 0;
}

static int open_log(const uint8_t *kek, rr_txlog_t **out)
{
	return open_log_sized(kek, TEST_FILE, out);
}

static int append_n(rr_txlog_t *log, int n, uint64_t term)
{
	rr_txlog_entry_t e[BATCH_MAX];
	uint64_t first = 0;
	uint64_t next = rr_txlog_last_index(log) + 1;

	CHECK(n <= BATCH_MAX);

	for (int i = 0; i < n; i++) {
		uint64_t idx = next + (uint64_t) i;
		uint32_t len = plen(idx, term);

		for (uint32_t j = 0; j < len; j++) {
			store[i][j] = pbyte(idx, term, j);
		}

		memset(&e[i], 0, sizeof(e[i]));
		e[i].term = term;
		e[i].kind = kind_of(idx);
		e[i].payload = store[i];
		e[i].payload_len = len;
	}

	CHECK(rr_txlog_append(log, e, (size_t) n, &first) == RR_OK && first == next);
	return 0;
}

/* Append count entries of term in batches and sync. */
static int fill(rr_txlog_t *log, uint64_t count, uint64_t term)
{
	while (count > 0) {
		int n = count > BATCH_MAX ? BATCH_MAX : (int) count;

		CHECK(append_n(log, n, term) == 0);
		count -= (uint64_t) n;
	}

	CHECK(rr_txlog_sync(log) == RR_OK);
	return 0;
}

static int check_read(rr_txlog_reader_t *r, uint64_t index, uint64_t term)
{
	rr_txlog_entry_t e;
	size_t used = 0;
	rr_status_t st = rr_txlog_reader_read(r, index, rd, sizeof(rd), &used, &e);

	if (st != RR_OK) {
		fprintf(stderr, "read of %llu failed with status %d\n", (unsigned long long) index,
		        (int) st);
	}

	CHECK(st == RR_OK);
	CHECK(e.index == index && e.group_id == GROUP && e.term == term);
	CHECK(e.kind == kind_of(index) && e.payload_len == plen(index, term));
	CHECK(used >= e.payload_len + RR_TXLOG_ENTRY_FIXED_BYTES + RR_BLOCK_CRC_BYTES);
	CHECK(e.payload_len == 0 || (e.payload >= rd && e.payload + e.payload_len <= rd + used));

	for (uint32_t j = 0; j < e.payload_len; j++) {
		CHECK(e.payload[j] == pbyte(index, term, j));
	}

	return 0;
}

static int open_reader(const uint8_t *kek, rr_txlog_reader_t **r)
{
	CHECK(rr_txlog_reader_open(DIR_NAME, GROUP, kek, r) == RR_OK);
	return 0;
}

static rr_status_t read_status(rr_txlog_reader_t *r, uint64_t index)
{
	rr_txlog_entry_t e;
	size_t used = 0;

	return rr_txlog_reader_read(r, index, rd, sizeof(rd), &used, &e);
}

static int test_order(const uint8_t *kek)
{
	rr_txlog_t *log;
	rr_txlog_reader_t *r;
	firsts_t f;

	clean();
	CHECK(open_log(kek, &log) == 0 && fill(log, 600, 1) == 0);
	list_firsts(&f);
	CHECK(f.n >= 4);

	uint64_t last = rr_txlog_last_index(log);

	CHECK(open_reader(kek, &r) == 0);

	for (uint64_t i = 1; i <= last; i++) {
		CHECK(check_read(r, i, 1) == 0);
	}

	CHECK(read_status(r, last + 1) == RR_ERR_NOT_FOUND);

	for (uint64_t i = last; i >= 1; i--) {
		CHECK(check_read(r, i, 1) == 0);
	}

	/* The first and the last entry of every file, jumping between files. */
	for (size_t k = 0; k < f.n; k++) {
		uint64_t end = k + 1 < f.n ? f.v[k + 1] - 1 : last;

		CHECK(check_read(r, end, 1) == 0);
		CHECK(check_read(r, f.v[k], 1) == 0);
		CHECK(check_read(r, f.v[f.n - 1 - k], 1) == 0);
	}

	CHECK(read_status(r, 0) == RR_ERR_INVALID);
	CHECK(read_status(r, last + 50) == RR_ERR_NOT_FOUND);
	rr_txlog_reader_close(r);
	rr_txlog_close(log);
	clean();
	return 0;
}

/* A finished file that still shows its zero reserve, as in the moment of a roll. */
static int test_zero_end(const uint8_t *kek)
{
	rr_txlog_t *log;
	rr_txlog_reader_t *r;
	firsts_t f;
	char path[256];
	rr_file_t file;

	clean();
	CHECK(open_log(kek, &log) == 0 && fill(log, 300, 1) == 0);
	rr_txlog_close(log);
	list_firsts(&f);
	CHECK(f.n >= 3);
	file_path(path, sizeof(path), f.v[0]);
	CHECK(rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE, &file) == RR_OK);
	CHECK(rr_file_prealloc(&file, TEST_FILE) == RR_OK);
	rr_file_close(&file);

	CHECK(open_reader(kek, &r) == 0);

	for (uint64_t i = 1; i <= f.v[2]; i++) {
		CHECK(check_read(r, i, 1) == 0);
	}

	rr_txlog_reader_close(r);
	clean();
	return 0;
}

static int test_sizes(const uint8_t *kek)
{
	static const uint32_t lens[] = {0, 1, 1024, 1024 * 1024, RR_TXLOG_ENTRY_MAX_BYTES, 10};
	rr_txlog_t *log;
	rr_txlog_reader_t *r;
	rr_txlog_entry_t e[6];
	rr_txlog_entry_t out;
	uint64_t first = 0;
	size_t used = 0;

	for (size_t i = 0; i < sizeof(big); i++) {
		big[i] = (uint8_t) (i * 13u);
	}

	clean();
	CHECK(open_log(kek, &log) == 0);
	memset(e, 0, sizeof(e));

	for (size_t i = 0; i < 6; i++) {
		e[i].term = 2;
		e[i].kind = RR_TXLOG_PREPARE;
		e[i].payload = big;
		e[i].payload_len = lens[i];
	}

	CHECK(rr_txlog_append(log, e, 6, &first) == RR_OK && first == 1);
	CHECK(rr_txlog_sync(log) == RR_OK);
	CHECK(open_reader(kek, &r) == 0);

	for (uint64_t i = 1; i <= 6; i++) {
		uint32_t len = lens[i - 1];

		CHECK(rr_txlog_reader_read(r, i, rd, sizeof(rd), &used, &out) == RR_OK);
		CHECK(out.payload_len == len && out.term == 2 && memcmp(out.payload, big, len) == 0);

		size_t want = len + RR_TXLOG_ENTRY_FIXED_BYTES + RR_BLOCK_CRC_BYTES +
		              (kek != NULL ? RR_AEAD_TAG_BYTES : 0u);

		CHECK(used == want);
	}

	/* A buffer one byte short says how much it needs, and the entry reads after that. */
	size_t need = 0;

	CHECK(rr_txlog_reader_read(r, 4, rd, 1024 * 1024, &need, &out) == RR_ERR_INVALID);
	CHECK(need > 1024 * 1024);
	CHECK(rr_txlog_reader_read(r, 4, rd, need - 1, &used, &out) == RR_ERR_INVALID && used == need);
	CHECK(rr_txlog_reader_read(r, 4, rd, need, &used, &out) == RR_OK && used == need);
	CHECK(out.payload_len == 1024 * 1024 && memcmp(out.payload, big, out.payload_len) == 0);
	CHECK(rr_txlog_reader_read(r, 2, NULL, 0, &used, &out) == RR_ERR_INVALID && used > 0);

	/* Entries packed one after the other in one buffer stay valid together. */
	size_t off = 0;
	rr_txlog_entry_t kept[3];

	for (uint64_t i = 1; i <= 3; i++) {
		CHECK(rr_txlog_reader_read(r, i, rd + off, sizeof(rd) - off, &used, &kept[i - 1]) == RR_OK);
		off += used;
	}

	for (size_t i = 0; i < 3; i++) {
		CHECK(kept[i].payload_len == lens[i] && memcmp(kept[i].payload, big, lens[i]) == 0);
	}

	rr_txlog_reader_close(r);
	rr_txlog_close(log);
	clean();
	return 0;
}

typedef struct live {
	const uint8_t *kek;
	rr_txlog_t *log;
	_Atomic uint64_t synced;
	_Atomic int failed;
} live_t;

static void *append_loop(void *arg)
{
	live_t *l = arg;
	uint64_t done = 0;

	while (done < LIVE_ENTRIES) {
		uint64_t left = LIVE_ENTRIES - done;
		int n = (int) (1 + done % BATCH_MAX);

		n = (uint64_t) n > left ? (int) left : n;

		if (append_n(l->log, n, 1) != 0 || rr_txlog_sync(l->log) != RR_OK) {
			atomic_store(&l->failed, 1);
			break;
		}

		done += (uint64_t) n;
		atomic_store_explicit(&l->synced, rr_txlog_synced_index(l->log), memory_order_release);
	}

	return NULL;
}

/* The reader follows the synced index of an appender on another thread, across many rolls. */
static int test_beside_appender(const uint8_t *kek)
{
	live_t l;
	rr_thread_t t;
	rr_txlog_reader_t *r;

	clean();
	memset(&l, 0, sizeof(l));
	l.kek = kek;
	atomic_init(&l.synced, 0);
	atomic_init(&l.failed, 0);
	CHECK(open_log(kek, &l.log) == 0);
	CHECK(open_reader(kek, &r) == 0);
	CHECK(rr_thread_create(&t, append_loop, &l) == RR_OK);

	uint64_t next = 1;
	int rc = 0;

	while (rc == 0 && next <= LIVE_ENTRIES && atomic_load(&l.failed) == 0) {
		uint64_t synced = atomic_load_explicit(&l.synced, memory_order_acquire);

		while (rc == 0 && next <= synced) {
			rc = check_read(r, next, 1);
			next++;
		}
	}

	CHECK(rr_thread_join(&t, NULL) == RR_OK);
	CHECK(rc == 0 && atomic_load(&l.failed) == 0);

	while (next <= rr_txlog_synced_index(l.log)) {
		CHECK(check_read(r, next, 1) == 0);
		next++;
	}

	CHECK(next == LIVE_ENTRIES + 1);
	rr_txlog_reader_close(r);
	rr_txlog_close(l.log);
	clean();
	return 0;
}

static int test_compact(const uint8_t *kek)
{
	rr_txlog_t *log;
	rr_txlog_reader_t *r;
	firsts_t f;

	clean();
	CHECK(open_log(kek, &log) == 0 && fill(log, 600, 1) == 0);
	list_firsts(&f);
	CHECK(f.n >= 4);
	CHECK(open_reader(kek, &r) == 0);

	/* The reader holds the second file open when the first two are deleted. */
	for (uint64_t i = 1; i <= f.v[1] + 2; i++) {
		CHECK(check_read(r, i, 1) == 0);
	}

	CHECK(rr_txlog_drop_before(log, f.v[2]) == RR_OK);
	CHECK(rr_txlog_first_index(log) == f.v[2]);

	for (uint64_t i = f.v[1] + 3; i <= rr_txlog_last_index(log); i++) {
		CHECK(check_read(r, i, 1) == 0);
	}

	CHECK(read_status(r, 1) == RR_ERR_NOT_FOUND);
	CHECK(read_status(r, f.v[2] - 1) == RR_ERR_NOT_FOUND);
	CHECK(check_read(r, f.v[2], 1) == 0);
	rr_txlog_reader_close(r);

	/* A new reader past a compaction finds the first file that is left. */
	CHECK(open_reader(kek, &r) == 0);
	CHECK(read_status(r, f.v[1]) == RR_ERR_NOT_FOUND);
	CHECK(check_read(r, f.v[3], 1) == 0);
	rr_txlog_reader_close(r);
	rr_txlog_close(log);
	clean();
	return 0;
}

/* Entries cut and written again under the same indexes: the reader sees the new ones. */
static int test_truncate(const uint8_t *kek)
{
	rr_txlog_t *log;
	rr_txlog_reader_t *r;
	firsts_t f;

	clean();
	CHECK(open_log(kek, &log) == 0 && fill(log, 300, 1) == 0);
	list_firsts(&f);
	CHECK(f.n >= 3);
	CHECK(open_reader(kek, &r) == 0);

	/* A cut inside the last file. */
	uint64_t last = rr_txlog_last_index(log);
	uint64_t cut = last - 3;

	for (uint64_t i = f.v[f.n - 1]; i < cut; i++) {
		CHECK(check_read(r, i, 1) == 0);
	}

	CHECK(rr_txlog_truncate_suffix(log, cut) == RR_OK && fill(log, 6, 2) == 0);

	for (uint64_t i = cut; i < cut + 6; i++) {
		CHECK(check_read(r, i, 2) == 0);
	}

	/* A cut that removes the later files: their indexes go into the older file again. */
	uint64_t at = f.v[1] - 10;

	for (uint64_t i = at - 3; i < at; i++) {
		CHECK(check_read(r, i, 1) == 0);
	}

	CHECK(rr_txlog_truncate_suffix(log, at) == RR_OK);
	CHECK(rr_txlog_file_count(log) == 1);
	CHECK(append_n(log, 1, 3) == 0 && rr_txlog_sync(log) == RR_OK);
	CHECK(rr_txlog_file_count(log) == 1);
	CHECK(check_read(r, at, 3) == 0);
	CHECK(fill(log, 200, 3) == 0 && rr_txlog_file_count(log) > 1);

	for (uint64_t i = at + 1; i <= rr_txlog_last_index(log); i++) {
		CHECK(check_read(r, i, 3) == 0);
	}

	for (uint64_t i = 1; i < at; i++) {
		CHECK(check_read(r, i, 1) == 0);
	}

	rr_txlog_reader_close(r);
	rr_txlog_close(log);
	clean();
	return 0;
}

static int test_install(const uint8_t *kek)
{
	rr_txlog_config_t cfg;
	rr_txlog_t *log;
	rr_txlog_reader_t *r;

	clean();
	memset(&cfg, 0, sizeof(cfg));
	cfg.dir = DIR_NAME;
	cfg.group_id = GROUP;
	cfg.file_bytes = TEST_FILE;
	cfg.kek = kek;
	CHECK(rr_txlog_install(&cfg, 100, 4) == RR_OK);
	CHECK(open_reader(kek, &r) == 0);
	CHECK(read_status(r, 100) == RR_ERR_NOT_FOUND);
	CHECK(read_status(r, 101) == RR_ERR_NOT_FOUND);
	CHECK(open_log(kek, &log) == 0 && fill(log, 100, 4) == 0);

	for (uint64_t i = 101; i <= 200; i++) {
		CHECK(check_read(r, i, 4) == 0);
	}

	rr_txlog_reader_close(r);
	rr_txlog_close(log);
	clean();
	return 0;
}

static int test_keys(void)
{
	rr_txlog_t *log;
	rr_txlog_reader_t *r;

	clean();
	CHECK(open_log(kek_a, &log) == 0 && fill(log, 3, 1) == 0);
	rr_txlog_close(log);
	CHECK(open_reader(kek_b, &r) == 0);
	CHECK(read_status(r, 1) == RR_ERR_CRYPTO);
	rr_txlog_reader_close(r);
	CHECK(open_reader(NULL, &r) == 0);
	CHECK(read_status(r, 1) == RR_ERR_INVALID);
	rr_txlog_reader_close(r);
	clean();

	CHECK(open_log(NULL, &log) == 0 && fill(log, 3, 1) == 0);
	rr_txlog_close(log);
	CHECK(open_reader(kek_a, &r) == 0);
	CHECK(read_status(r, 1) == RR_ERR_INVALID);
	rr_txlog_reader_close(r);

	/* Another group's log is not this reader's. */
	CHECK(rr_txlog_reader_open(DIR_NAME, GROUP + 1, NULL, &r) == RR_OK);
	CHECK(read_status(r, 1) == RR_ERR_CORRUPT);
	rr_txlog_reader_close(r);
	clean();

	char long_dir[600];

	memset(long_dir, 'a', sizeof(long_dir) - 1);
	long_dir[sizeof(long_dir) - 1] = '\0';
	CHECK(rr_txlog_reader_open(long_dir, GROUP, NULL, &r) == RR_ERR_INVALID);
	CHECK(rr_txlog_reader_open(NULL, GROUP, NULL, &r) == RR_ERR_INVALID);
	CHECK(open_reader(NULL, &r) == 0);
	CHECK(read_status(r, 1) == RR_ERR_NOT_FOUND);
	rr_txlog_reader_close(r);
	rr_txlog_reader_close(NULL);
	return 0;
}

static int poke(const char *path, uint64_t off, const uint8_t *bytes, size_t len)
{
	rr_file_t file;

	CHECK(rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE, &file) == RR_OK);
	CHECK(rr_file_pwrite(&file, bytes, len, off) == RR_OK);
	rr_file_close(&file);
	return 0;
}

static int flip(const char *path, uint64_t off)
{
	rr_file_t file;
	uint8_t b = 0;
	size_t n = 0;

	CHECK(rr_file_open(path, RR_FILE_READ, &file) == RR_OK);
	CHECK(rr_file_pread(&file, &b, 1, off, &n) == RR_OK && n == 1);
	rr_file_close(&file);
	b ^= 0x5a;
	return poke(path, off, &b, 1);
}

/* The offset of the block of entry 2 in the first file: entry 1 is the first block. */
static uint64_t second_block(const uint8_t *kek)
{
	return RR_FILE_HEADER_BYTES + RR_BLOCK_HEADER_BYTES + plen(1, 1) + RR_TXLOG_ENTRY_FIXED_BYTES +
	       RR_BLOCK_CRC_BYTES + (kek != NULL ? RR_AEAD_TAG_BYTES : 0u);
}

static int damaged_read(const uint8_t *kek, uint64_t off, rr_status_t want)
{
	rr_txlog_t *log;
	rr_txlog_reader_t *r;
	char path[256];

	clean();
	CHECK(open_log(kek, &log) == 0 && fill(log, 5, 1) == 0);
	rr_txlog_close(log);
	file_path(path, sizeof(path), 1);
	CHECK(flip(path, off) == 0);
	CHECK(open_reader(kek, &r) == 0);
	CHECK(check_read(r, 1, 1) == 0);
	CHECK(read_status(r, 2) == want);
	rr_txlog_reader_close(r);
	clean();
	return 0;
}

static int test_damage(const uint8_t *kek)
{
	uint64_t b2 = second_block(kek);

	CHECK(damaged_read(kek, b2 + 8, RR_ERR_CORRUPT) == 0);  /* index in the header */
	CHECK(damaged_read(kek, b2 + 24, RR_ERR_CORRUPT) == 0); /* time: covered by the CRC or tag */
	CHECK(damaged_read(kek, b2 + RR_BLOCK_HEADER_BYTES + 3, RR_ERR_CORRUPT) == 0); /* body */

	uint64_t body_end =
	    b2 + RR_BLOCK_HEADER_BYTES + plen(2, 1) + RR_TXLOG_ENTRY_FIXED_BYTES + RR_BLOCK_CRC_BYTES;

	CHECK(damaged_read(kek, body_end - 1, RR_ERR_CORRUPT) == 0); /* CRC, or ciphertext */

	if (kek != NULL) {
		CHECK(damaged_read(kek, body_end + 2, RR_ERR_CORRUPT) == 0); /* tag */
	}

	/* A file that ends inside a block. */
	rr_txlog_t *log;
	rr_txlog_reader_t *r;
	char path[256];
	rr_file_t file;

	clean();
	CHECK(open_log(kek, &log) == 0 && fill(log, 5, 1) == 0);
	rr_txlog_close(log);
	file_path(path, sizeof(path), 1);
	CHECK(rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE, &file) == RR_OK);
	CHECK(rr_file_truncate(&file, b2 + RR_BLOCK_HEADER_BYTES + 2) == RR_OK);
	rr_file_close(&file);
	CHECK(open_reader(kek, &r) == 0);
	CHECK(read_status(r, 2) == RR_ERR_CORRUPT);
	CHECK(rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE, &file) == RR_OK);
	CHECK(rr_file_truncate(&file, b2 + 20) == RR_OK);
	rr_file_close(&file);
	CHECK(read_status(r, 2) == RR_ERR_CORRUPT);

	/* Zeros where an entry must be: the file ends there and no next file holds it. */
	static const uint8_t zeros[RR_BLOCK_HEADER_BYTES];

	CHECK(rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE, &file) == RR_OK);
	CHECK(rr_file_truncate(&file, TEST_FILE) == RR_OK);
	rr_file_close(&file);
	CHECK(poke(path, b2, zeros, sizeof(zeros)) == 0);
	CHECK(read_status(r, 2) == RR_ERR_NOT_FOUND);
	CHECK(read_status(r, 3) == RR_ERR_NOT_FOUND);
	rr_txlog_reader_close(r);
	clean();
	return 0;
}

/* A whole, valid block at the place of another index: only the index check finds it. */
static int test_moved_block(const uint8_t *kek)
{
	rr_txlog_t *log;
	rr_txlog_reader_t *r;
	char path[256];
	rr_file_t file;
	uint8_t blk[1024];
	size_t n = 0;
	uint64_t b2 = second_block(kek);
	size_t len = (size_t) (b2 - RR_FILE_HEADER_BYTES);

	clean();
	CHECK(open_log(kek, &log) == 0 && fill(log, 5, 1) == 0);
	rr_txlog_close(log);
	file_path(path, sizeof(path), 1);
	CHECK(len <= sizeof(blk));
	CHECK(rr_file_open(path, RR_FILE_READ, &file) == RR_OK);
	CHECK(rr_file_pread(&file, blk, len, RR_FILE_HEADER_BYTES, &n) == RR_OK && n == len);
	rr_file_close(&file);
	CHECK(poke(path, b2, blk, len) == 0);
	CHECK(open_reader(kek, &r) == 0);
	CHECK(check_read(r, 1, 1) == 0);
	CHECK(read_status(r, 2) == RR_ERR_CORRUPT);
	rr_txlog_reader_close(r);
	clean();
	return 0;
}

/* A sound block or file of another group, in a log without encryption. */
static int test_foreign_group(void)
{
	rr_txlog_t *log;
	rr_txlog_reader_t *r;
	char path[256];
	uint8_t blk[1024];
	uint8_t raw[RR_FILE_HEADER_BYTES];
	rr_file_header_t hdr;
	rr_file_t file;
	size_t n = 0;
	size_t total = 0;
	rr_txlog_entry_t e;
	rr_block_header_t h;

	clean();
	CHECK(open_log(NULL, &log) == 0 && fill(log, 5, 1) == 0);
	rr_txlog_close(log);
	file_path(path, sizeof(path), 1);

	memset(&e, 0, sizeof(e));
	e.term = 1;
	e.kind = kind_of(2);
	e.group_id = GROUP + 1;
	e.payload = blk;
	e.payload_len = 0;
	memset(&h, 0, sizeof(h));
	h.record_count = 1;
	h.base_offset = 2;
	h.base_seq = 1;
	rr_txlog_entry_encode(&e, blk + RR_BLOCK_HEADER_BYTES);
	CHECK(rr_block_seal(&h, NULL, blk, rr_txlog_entry_body_len(&e), &total) == RR_OK);
	CHECK(poke(path, second_block(NULL), blk, total) == 0);
	CHECK(open_reader(NULL, &r) == 0);
	CHECK(check_read(r, 1, 1) == 0);
	CHECK(read_status(r, 2) == RR_ERR_CORRUPT);
	rr_txlog_reader_close(r);
	clean();

	CHECK(open_log(NULL, &log) == 0 && fill(log, 5, 1) == 0);
	rr_txlog_close(log);
	CHECK(rr_file_open(path, RR_FILE_READ, &file) == RR_OK);
	CHECK(rr_file_pread(&file, raw, sizeof(raw), 0, &n) == RR_OK && n == sizeof(raw));
	rr_file_close(&file);
	CHECK(rr_file_header_decode(raw, &hdr) == RR_OK);
	hdr.group_id = GROUP + 1;
	rr_file_header_encode(&hdr, raw);
	CHECK(poke(path, 0, raw, sizeof(raw)) == 0);
	CHECK(open_reader(NULL, &r) == 0);
	CHECK(read_status(r, 1) == RR_ERR_CORRUPT);
	rr_txlog_reader_close(r);
	clean();
	return 0;
}

/* Walks that cross many chunk reads, a block larger than a chunk, and damage deep in a file. */
static int test_long_walk(const uint8_t *kek)
{
	rr_txlog_t *log;
	rr_txlog_reader_t *r;
	rr_txlog_entry_t e;
	firsts_t f;
	uint64_t first = 0;

	clean();
	CHECK(open_log_sized(kek, 3u * 1024u * 1024u, &log) == 0 && fill(log, 5000, 1) == 0);

	uint64_t big_at = rr_txlog_last_index(log) + 1;

	memset(&e, 0, sizeof(e));
	e.term = 1;
	e.kind = kind_of(big_at);
	e.payload = big;
	e.payload_len = 2u * 1024u * 1024u;
	CHECK(rr_txlog_append(log, &e, 1, &first) == RR_OK && first == big_at);
	CHECK(fill(log, 20000, 1) == 0);
	list_firsts(&f);
	CHECK(f.n >= 3);

	uint64_t last = rr_txlog_last_index(log);
	uint64_t targets[] = {f.v[1] - 1, big_at - 1, big_at + 2, f.v[1] + 4000, last, 2, 777};

	for (size_t k = 0; k < sizeof(targets) / sizeof(targets[0]); k++) {
		CHECK(open_reader(kek, &r) == 0);
		CHECK(check_read(r, targets[k], 1) == 0);
		CHECK(check_read(r, targets[k] - 1, 1) == 0);
		rr_txlog_reader_close(r);
	}

	CHECK(open_reader(kek, &r) == 0);
	CHECK(read_status(r, big_at) == RR_OK);
	CHECK(check_read(r, big_at + 1, 1) == 0);
	CHECK(check_read(r, 4000, 1) == 0);
	rr_txlog_reader_close(r);
	rr_txlog_close(log);

	/* Damage to a header in the middle of a long walk is found by a read past it. */
	char path[256];
	uint64_t off = 0;
	uint8_t junk = 0x77;

	CHECK(open_reader(kek, &r) == 0);
	CHECK(check_read(r, 3000, 1) == 0);
	rr_txlog_reader_close(r);
	CHECK(open_reader(kek, &r) == 0);
	CHECK(check_read(r, 2999, 1) == 0);

	for (uint64_t i = 1; i <= 2999; i++) {
		off += RR_BLOCK_HEADER_BYTES + plen(i, 1) + RR_TXLOG_ENTRY_FIXED_BYTES +
		       RR_BLOCK_CRC_BYTES + (kek != NULL ? RR_AEAD_TAG_BYTES : 0u);
	}

	file_path(path, sizeof(path), 1);
	CHECK(poke(path, RR_FILE_HEADER_BYTES + off + 9, &junk, 1) == 0);
	rr_txlog_reader_close(r);
	CHECK(open_reader(kek, &r) == 0);
	CHECK(check_read(r, 2999, 1) == 0);
	CHECK(read_status(r, 3000) == RR_ERR_CORRUPT);
	CHECK(read_status(r, 4500) == RR_ERR_CORRUPT);
	rr_txlog_reader_close(r);
	clean();
	return 0;
}

/* A block that claims more bytes than the largest entry fails before anything is read. */
static int test_length_bound(const uint8_t *kek)
{
	rr_txlog_t *log;
	rr_txlog_reader_t *r;
	rr_txlog_entry_t e;
	char path[256];
	uint8_t len[4];
	size_t used = 1;
	uint32_t over = RR_TXLOG_ENTRY_FIXED_BYTES + RR_TXLOG_ENTRY_MAX_BYTES + RR_BLOCK_CRC_BYTES + 1;

	clean();
	CHECK(open_log(kek, &log) == 0 && fill(log, 50, 1) == 0);
	file_path(path, sizeof(path), 1);
	rr_put_le32(len, over);
	CHECK(poke(path, second_block(kek), len, sizeof(len)) == 0);

	CHECK(open_reader(kek, &r) == 0);
	CHECK(rr_txlog_reader_read(r, 2, rd, 1024, &used, &e) == RR_ERR_CORRUPT && used == 0);
	rr_txlog_reader_close(r);
	CHECK(open_reader(kek, &r) == 0);
	CHECK(read_status(r, 45) == RR_ERR_CORRUPT);
	rr_txlog_reader_close(r);

	rr_txlog_buf_free(&rbuf);
	CHECK(rr_txlog_read(log, 2, &rbuf, &e) == RR_ERR_CORRUPT && rbuf.cap == 0);

	/* One byte less is a length the log can hold: the reader asks for the room. */
	rr_put_le32(len, over - 1);
	CHECK(poke(path, second_block(kek), len, sizeof(len)) == 0);
	CHECK(open_reader(kek, &r) == 0);
	CHECK(rr_txlog_reader_read(r, 2, rd, 1024, &used, &e) == RR_ERR_INVALID);
	CHECK(used == (size_t) (over - 1) + (kek != NULL ? RR_AEAD_TAG_BYTES : 0u));
	rr_txlog_reader_close(r);
	rr_txlog_close(log);
	clean();
	return 0;
}

static uint64_t rng_state;

static uint64_t rng(void)
{
	rng_state = rng_state * 6364136223846793005ull + 1442695040888963407ull;
	return rng_state >> 33;
}

static int damage_one(uint64_t seed, const uint8_t *kek)
{
	firsts_t f;
	char path[256];
	rr_file_t file;
	uint64_t size = 0;

	rng_state = seed;
	list_firsts(&f);
	CHECK(f.n > 0);
	file_path(path, sizeof(path), f.v[rng() % f.n]);
	CHECK(rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE, &file) == RR_OK);
	CHECK(rr_file_size(&file, &size) == RR_OK && size > 0);

	uint64_t off = rng() % size;

	switch (rng() % 3) {
		case 0: {
			uint8_t b = (uint8_t) (1u + rng() % 255u);
			uint8_t old = 0;
			size_t n = 0;

			CHECK(rr_file_pread(&file, &old, 1, off, &n) == RR_OK && n == 1);
			old ^= b;
			CHECK(rr_file_pwrite(&file, &old, 1, off) == RR_OK);
			break;
		}

		case 1:
			CHECK(rr_file_truncate(&file, off) == RR_OK);
			break;

		default: {
			static const uint8_t zeros[300];
			size_t n = (size_t) (1 + rng() % sizeof(zeros));

			CHECK(rr_file_pwrite(&file, zeros, n, off) == RR_OK);
			break;
		}
	}

	rr_file_close(&file);

	rr_txlog_reader_t *r;

	CHECK(open_reader(kek, &r) == 0);

	for (uint64_t k = 0; k < 400; k++) {
		uint64_t i = k < 200 ? k + 1 : 1 + rng() % 200;
		rr_txlog_entry_t e;
		size_t used = 0;
		rr_status_t st = rr_txlog_reader_read(r, i, rd, sizeof(rd), &used, &e);

		/* Damage is an error, never a wrong entry. */
		CHECK(st != RR_OK || check_read(r, i, 1) == 0);
	}

	rr_txlog_reader_close(r);
	return 0;
}

static int test_random_damage(const uint8_t *kek)
{
	for (uint64_t seed = 1; seed <= DAMAGE_ROUNDS; seed++) {
		rr_txlog_t *log;

		clean();
		CHECK(open_log(kek, &log) == 0 && fill(log, 200, 1) == 0);
		rr_txlog_close(log);

		if (damage_one(seed, kek) != 0) {
			fprintf(stderr, "random damage failed at seed %llu\n", (unsigned long long) seed);
			return 1;
		}
	}

	clean();
	return 0;
}

int main(void)
{
	CHECK(rr_crypto_random(kek_a, sizeof(kek_a)) == RR_OK);
	CHECK(rr_crypto_random(kek_b, sizeof(kek_b)) == RR_OK);

	const uint8_t *modes[2] = {NULL, kek_a};

	for (int i = 0; i < 2; i++) {
		const uint8_t *k = modes[i];

		if (test_order(k) != 0 || test_zero_end(k) != 0 || test_sizes(k) != 0 ||
		    test_long_walk(k) != 0 || test_beside_appender(k) != 0 || test_compact(k) != 0 ||
		    test_truncate(k) != 0 || test_install(k) != 0 || test_damage(k) != 0 ||
		    test_moved_block(k) != 0 || test_length_bound(k) != 0 || test_random_damage(k) != 0) {
			return 1;
		}
	}

	if (test_keys() != 0 || test_foreign_group() != 0) {
		return 1;
	}

	rr_txlog_buf_free(&rbuf);
	puts("txlog_reader: ok");
	return 0;
}
