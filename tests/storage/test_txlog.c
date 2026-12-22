/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/format/block.h"
#include "ratchet/format/file_header.h"
#include "ratchet/format/synced_mark.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/io_stats.h"
#include "ratchet/storage/storage_test.h"
#include "ratchet/storage/txlog.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR_NAME "test_txlog.d"
#define GROUP 7u
#define BATCH_MAX 16
#define SMALL_FILE 2048u
#define TEST_FILE (60u * 1024u)

static uint8_t kek_a[RR_KEY_BYTES];
static uint8_t kek_b[RR_KEY_BYTES];
static uint8_t store[BATCH_MAX][1024];
static uint8_t big[RR_TXLOG_ENTRY_MAX_BYTES];
static uint8_t orig[1 << 16];
static uint8_t work[1 << 16];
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

	(void) ctx;
	snprintf(path, sizeof(path), "%s/%s", DIR_NAME, name);
	return rr_file_unlink(path);
}

static void clean(void)
{
	if (rr_dir_list(DIR_NAME, unlink_visit, NULL) == RR_OK) {
		rr_dir_remove(DIR_NAME);
	}
}

static rr_status_t count_visit(const char *name, void *ctx)
{
	if (strncmp(name, "log-", 4) == 0) {
		(*(size_t *) ctx)++;
	}

	return RR_OK;
}

static size_t file_count(void)
{
	size_t n = 0;

	rr_dir_list(DIR_NAME, count_visit, &n);
	return n;
}

typedef struct firsts {
	uint64_t v[64];
	size_t n;
} firsts_t;

static rr_status_t firsts_visit(const char *name, void *ctx)
{
	firsts_t *f = ctx;
	unsigned long long v = 0;

	if (strncmp(name, "log-", 4) == 0 && sscanf(name + 4, "%llu", &v) == 1 && f->n < 64) {
		f->v[f->n++] = v;
	}

	return RR_OK;
}

/* The first indexes of the log files, in no fixed order. */
static void list_firsts(firsts_t *f)
{
	f->n = 0;
	rr_dir_list(DIR_NAME, firsts_visit, f);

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

static int open_log(const uint8_t *kek, uint64_t file_bytes, rr_txlog_t **out)
{
	rr_txlog_config_t cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.dir = DIR_NAME;
	cfg.group_id = GROUP;
	cfg.file_bytes = file_bytes != 0 ? file_bytes : TEST_FILE;
	cfg.kek = kek;
	rr_status_t st = rr_txlog_open(&cfg, out);

	if (st != RR_OK) {
		fprintf(stderr, "open failed with status %d\n", (int) st);
	}

	CHECK(st == RR_OK);
	return 0;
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
	CHECK(rr_txlog_last_index(log) == next + (uint64_t) n - 1);
	return 0;
}

static int check_entry(rr_txlog_t *log, uint64_t index)
{
	rr_txlog_entry_t e;

	CHECK(rr_txlog_read(log, index, &rbuf, &e) == RR_OK);
	CHECK(e.index == index && e.group_id == GROUP && e.term >= 1);
	CHECK(e.kind == kind_of(index) && e.payload_len == plen(index, e.term));

	for (uint32_t j = 0; j < e.payload_len; j++) {
		CHECK(e.payload[j] == pbyte(index, e.term, j));
	}

	return 0;
}

static int check_all(rr_txlog_t *log)
{
	for (uint64_t i = rr_txlog_first_index(log); i <= rr_txlog_last_index(log); i++) {
		CHECK(check_entry(log, i) == 0);
	}

	return 0;
}

static int test_basic(const uint8_t *kek)
{
	rr_txlog_t *log;
	rr_txlog_entry_t e;

	clean();
	CHECK(open_log(kek, 0, &log) == 0);
	CHECK(rr_txlog_first_index(log) == 1 && rr_txlog_last_index(log) == 0);
	CHECK(rr_txlog_last_term(log) == 0 && rr_txlog_synced_index(log) == 0);
	CHECK(rr_txlog_read(log, 1, &rbuf, &e) == RR_ERR_NOT_FOUND);

	CHECK(append_n(log, 5, 1) == 0);
	CHECK(rr_txlog_synced_index(log) == 0);
	CHECK(rr_txlog_sync(log) == RR_OK && rr_txlog_synced_index(log) == 5);
	CHECK(append_n(log, 3, 2) == 0);
	CHECK(rr_txlog_last_term(log) == 2 && rr_txlog_synced_index(log) == 5);
	CHECK(check_all(log) == 0);
	CHECK(rr_txlog_read(log, 0, &rbuf, &e) == RR_ERR_NOT_FOUND);
	CHECK(rr_txlog_read(log, 9, &rbuf, &e) == RR_ERR_NOT_FOUND);
	rr_txlog_close(log);

	CHECK(open_log(kek, 0, &log) == 0);
	CHECK(rr_txlog_first_index(log) == 1 && rr_txlog_last_index(log) == 8);
	CHECK(rr_txlog_last_term(log) == 2 && rr_txlog_synced_index(log) == 8);
	CHECK(check_all(log) == 0);
	CHECK(append_n(log, 2, 2) == 0 && rr_txlog_sync(log) == RR_OK);
	CHECK(check_all(log) == 0);
	rr_txlog_close(log);
	clean();
	return 0;
}

static int test_rolling_and_drop(const uint8_t *kek)
{
	rr_txlog_t *log;

	clean();
	CHECK(open_log(kek, SMALL_FILE, &log) == 0);

	for (int i = 0; i < 10; i++) {
		CHECK(append_n(log, 10, 1 + (uint64_t) i / 4) == 0);
	}

	CHECK(rr_txlog_sync(log) == RR_OK && file_count() >= 5);
	CHECK(check_all(log) == 0);

	/* Backwards and strided reads also cross file and index boundaries. */
	for (uint64_t i = 100; i >= 1; i--) {
		CHECK(check_entry(log, i) == 0);
	}

	for (uint64_t i = 1; i <= 100; i += 37) {
		CHECK(check_entry(log, i) == 0 && check_entry(log, 101 - i) == 0);
	}

	rr_txlog_close(log);
	CHECK(open_log(kek, SMALL_FILE, &log) == 0);
	CHECK(rr_txlog_last_index(log) == 100 && rr_txlog_last_term(log) == 3);
	CHECK(check_all(log) == 0);

	size_t before = file_count();

	CHECK(rr_txlog_drop_before(log, 50) == RR_OK);
	CHECK(file_count() < before);
	CHECK(rr_txlog_first_index(log) <= 50 && rr_txlog_first_index(log) > 1);

	rr_txlog_entry_t e;

	CHECK(rr_txlog_read(log, rr_txlog_first_index(log) - 1, &rbuf, &e) == RR_ERR_NOT_FOUND);
	CHECK(check_all(log) == 0);
	CHECK(rr_txlog_drop_before(log, 1000) == RR_OK && file_count() == 1);
	CHECK(rr_txlog_last_index(log) == 100 && check_entry(log, 100) == 0);
	CHECK(append_n(log, 4, 3) == 0 && rr_txlog_sync(log) == RR_OK);
	rr_txlog_close(log);

	CHECK(open_log(kek, SMALL_FILE, &log) == 0);
	CHECK(rr_txlog_last_index(log) == 104 && check_all(log) == 0);
	CHECK(rr_txlog_truncate_suffix(log, rr_txlog_first_index(log)) == RR_ERR_INVALID);
	CHECK(rr_txlog_truncate_suffix(log, 1) == RR_ERR_INVALID);
	rr_txlog_close(log);
	clean();
	return 0;
}

#ifdef RR_TEST_HOOKS
/* The zeros of a cut reach the disk before the next append can write over them. */
static int test_truncate_synced(const uint8_t *kek)
{
	rr_txlog_t *log;
	rr_io_stats_t before;
	rr_io_stats_t after;

	clean();
	CHECK(open_log(kek, 0, &log) == 0);
	CHECK(append_n(log, 9, 1) == 0 && rr_txlog_sync(log) == RR_OK);
	rr_io_stats_get(&before);
	CHECK(rr_txlog_truncate_suffix(log, 5) == RR_OK);
	rr_io_stats_get(&after);
	CHECK(after.sync_calls == before.sync_calls + 1);
	CHECK(rr_txlog_last_index(log) == 4 && check_all(log) == 0);
	rr_txlog_close(log);
	clean();
	return 0;
}

#endif

static int test_truncate(const uint8_t *kek)
{
	static const uint64_t points[] = {101, 100, 70, 65, 64, 33, 32, 31, 2, 1};

	for (size_t p = 0; p < sizeof(points) / sizeof(points[0]); p++) {
		rr_txlog_t *log;
		uint64_t from = points[p];

		clean();
		CHECK(open_log(kek, SMALL_FILE, &log) == 0);

		for (int i = 0; i < 10; i++) {
			CHECK(append_n(log, 10, 1) == 0);
		}

		CHECK(rr_txlog_sync(log) == RR_OK);
		CHECK(rr_txlog_truncate_suffix(log, from) == RR_OK);

		uint64_t last = from > 100 ? 100 : from - 1;

		CHECK(rr_txlog_last_index(log) == last);
		CHECK(rr_txlog_synced_index(log) <= last);
		CHECK(rr_txlog_last_term(log) == (last == 0 ? 0 : 1));
		CHECK(check_all(log) == 0);

		rr_txlog_entry_t e;

		CHECK(rr_txlog_read(log, last + 1, &rbuf, &e) == RR_ERR_NOT_FOUND);
		CHECK(append_n(log, 7, 2) == 0 && rr_txlog_sync(log) == RR_OK);
		CHECK(rr_txlog_last_index(log) == last + 7 && rr_txlog_last_term(log) == 2);
		CHECK(check_all(log) == 0);
		rr_txlog_close(log);

		CHECK(open_log(kek, SMALL_FILE, &log) == 0);
		CHECK(rr_txlog_last_index(log) == last + 7 && check_all(log) == 0);
		rr_txlog_close(log);
	}

	clean();
	return 0;
}

static int file_size_of(const char *path, uint64_t *size)
{
	rr_file_t f;

	CHECK(rr_file_open(path, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_size(&f, size) == RR_OK);
	rr_file_close(&f);
	return 0;
}

static int load_file(const char *path, size_t *len)
{
	rr_file_t f;
	uint64_t size;

	CHECK(rr_file_open(path, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_size(&f, &size) == RR_OK && size <= sizeof(orig));
	CHECK(rr_file_pread(&f, orig, (size_t) size, 0, len) == RR_OK && *len == size);
	rr_file_close(&f);
	return 0;
}

static int store_file(const char *path, const uint8_t *bytes, size_t len)
{
	rr_file_t f;

	rr_file_unlink(path);
	CHECK(rr_file_open(path, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, bytes, len, 0) == RR_OK);
	rr_file_close(&f);
	return 0;
}

static int tail_is_zero(const char *path, uint64_t from)
{
	uint64_t size;
	size_t len;

	CHECK(load_file(path, &len) == 0);
	size = len;

	for (uint64_t i = from; i < size; i++) {
		CHECK(orig[i] == 0);
	}

	return 0;
}

static int test_torn_tail(const uint8_t *kek)
{
	rr_txlog_t *log;
	char path[256];
	uint64_t s9;
	uint64_t s10;
	size_t len;

	clean();
	CHECK(open_log(kek, 0, &log) == 0);
	CHECK(append_n(log, 9, 1) == 0 && rr_txlog_sync(log) == RR_OK);
	file_path(path, sizeof(path), 1);
	s9 = rr_txlog_active_bytes(log);
	CHECK(append_n(log, 1, 2) == 0 && rr_txlog_sync(log) == RR_OK);
	s10 = rr_txlog_active_bytes(log);
	CHECK(s10 > s9);
	rr_txlog_close(log);
	CHECK(load_file(path, &len) == 0 && len == TEST_FILE);
	memcpy(work, orig, len);

	for (size_t cut = (size_t) s9; cut < (size_t) s10; cut += (cut - (size_t) s9 < 80 ? 1 : 13)) {
		/* A short file, as an older version left it. Open reserves the rest. */
		CHECK(store_file(path, work, cut) == 0);
		CHECK(open_log(kek, 0, &log) == 0);
		CHECK(rr_txlog_last_index(log) == 9 && rr_txlog_last_term(log) == 1);
		CHECK(rr_txlog_synced_index(log) == 9 && rr_txlog_active_bytes(log) == s9);
		CHECK(append_n(log, 1, 2) == 0 && rr_txlog_sync(log) == RR_OK);
		CHECK(check_all(log) == 0);
		rr_txlog_close(log);

		uint64_t size;

		CHECK(file_size_of(path, &size) == 0 && size == TEST_FILE);
	}

	/* The same cuts, with the file keeping its full length and a zero tail. */
	clean();
	CHECK(open_log(kek, 0, &log) == 0);
	CHECK(append_n(log, 9, 1) == 0 && append_n(log, 1, 2) == 0 && rr_txlog_sync(log) == RR_OK);
	rr_txlog_close(log);
	CHECK(load_file(path, &len) == 0 && len == TEST_FILE);
	memcpy(work, orig, len);

	for (size_t cut = (size_t) s9; cut < (size_t) s10; cut += (cut - (size_t) s9 < 80 ? 1 : 13)) {
		memcpy(orig, work, len);
		memset(orig + cut, 0, len - cut);
		CHECK(store_file(path, orig, len) == 0);
		CHECK(open_log(kek, 0, &log) == 0);
		CHECK(rr_txlog_last_index(log) == 9 && rr_txlog_last_term(log) == 1);
		CHECK(rr_txlog_synced_index(log) == 9 && rr_txlog_active_bytes(log) == s9);
		CHECK(append_n(log, 1, 2) == 0 && rr_txlog_sync(log) == RR_OK);
		CHECK(check_all(log) == 0);
		rr_txlog_close(log);
	}

	/* Garbage after a zero header in the last file is cleaned, and earlier entries stay. */
	memcpy(orig, work, len);
	memset(orig + s9, 0, 64);
	CHECK(store_file(path, orig, len) == 0);
	CHECK(open_log(kek, 0, &log) == 0 && rr_txlog_last_index(log) == 9);
	CHECK(rr_txlog_active_bytes(log) == s9);
	rr_txlog_close(log);
	CHECK(tail_is_zero(path, s9) == 0);

	clean();
	return 0;
}

static int grow_file(const char *path, uint64_t len)
{
	rr_file_t f;

	CHECK(rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE, &f) == RR_OK);
	CHECK(rr_file_prealloc(&f, len) == RR_OK);
	rr_file_close(&f);
	return 0;
}

static int test_prealloc(const uint8_t *kek)
{
	rr_txlog_t *log;
	firsts_t f;
	char path[256];
	uint64_t size;

	clean();
	CHECK(open_log(kek, SMALL_FILE, &log) == 0);
	CHECK(append_n(log, 3, 1) == 0 && rr_txlog_sync(log) == RR_OK);
	file_path(path, sizeof(path), 1);
	CHECK(file_size_of(path, &size) == 0 && size == SMALL_FILE);
	CHECK(rr_txlog_active_bytes(log) > RR_FILE_HEADER_BYTES);
	CHECK(rr_txlog_active_bytes(log) < SMALL_FILE);

	/* A roll gives back the unused part of the old file. No file is above the reserved size. */
	for (int i = 0; i < 10; i++) {
		CHECK(append_n(log, 10, 1) == 0);
	}

	CHECK(rr_txlog_sync(log) == RR_OK);
	list_firsts(&f);
	CHECK(f.n >= 5);

	for (size_t i = 0; i < f.n; i++) {
		file_path(path, sizeof(path), f.v[i]);
		CHECK(file_size_of(path, &size) == 0);
		CHECK(i + 1 == f.n ? size == SMALL_FILE
		                   : (size <= SMALL_FILE && size > RR_FILE_HEADER_BYTES));
	}

	/* A cut keeps the file length and zeroes the removed bytes. */
	uint64_t last = rr_txlog_last_index(log);

	CHECK(rr_txlog_truncate_suffix(log, last) == RR_OK && rr_txlog_sync(log) == RR_OK);
	CHECK(rr_txlog_last_index(log) == last - 1 && check_all(log) == 0);
	list_firsts(&f);
	file_path(path, sizeof(path), f.v[f.n - 1]);
	CHECK(file_size_of(path, &size) == 0 && size == SMALL_FILE);
	CHECK(tail_is_zero(path, rr_txlog_active_bytes(log)) == 0);

	/* A cut that removes newer files reserves the file that becomes the newest. */
	CHECK(rr_txlog_truncate_suffix(log, f.v[1] + 1) == RR_OK && rr_txlog_sync(log) == RR_OK);
	list_firsts(&f);
	CHECK(f.n == 2);
	file_path(path, sizeof(path), f.v[1]);
	CHECK(file_size_of(path, &size) == 0 && size == SMALL_FILE);
	CHECK(append_n(log, 4, 2) == 0 && rr_txlog_sync(log) == RR_OK && check_all(log) == 0);
	rr_txlog_close(log);

	/* An old file with a zero tail (a crash after the next file was made) is cut to its used size.
	 */
	list_firsts(&f);
	file_path(path, sizeof(path), f.v[0]);

	uint64_t used0;

	CHECK(file_size_of(path, &used0) == 0 && used0 < SMALL_FILE);
	CHECK(grow_file(path, SMALL_FILE) == 0);
	CHECK(open_log(kek, SMALL_FILE, &log) == 0 && check_all(log) == 0);
	rr_txlog_close(log);
	CHECK(file_size_of(path, &size) == 0 && size == used0);

	/* Data in that tail is damage. */
	CHECK(grow_file(path, SMALL_FILE) == 0);
	CHECK(load_file(path, &(size_t) {0}) == 0);
	orig[SMALL_FILE - 1] = 1;
	CHECK(store_file(path, orig, SMALL_FILE) == 0);

	rr_txlog_config_t cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.dir = DIR_NAME;
	cfg.group_id = GROUP;
	cfg.file_bytes = SMALL_FILE;
	cfg.kek = kek;
	CHECK(rr_txlog_open(&cfg, &log) == RR_ERR_CORRUPT);
	clean();
	return 0;
}

static int test_compact(const uint8_t *kek)
{
	rr_txlog_t *log;
	firsts_t f;
	char path[256];
	uint64_t size;
	uint64_t total = 0;

	clean();
	CHECK(open_log(kek, SMALL_FILE, &log) == 0);

	for (int i = 0; i < 10; i++) {
		CHECK(append_n(log, 10, 1) == 0);
	}

	CHECK(rr_txlog_sync(log) == RR_OK);
	list_firsts(&f);
	CHECK(f.n >= 8);

	/* The total is what the files use: the cut old files and the used part of the newest. */
	uint64_t expect = rr_txlog_active_bytes(log);

	for (size_t i = 0; i + 1 < f.n; i++) {
		file_path(path, sizeof(path), f.v[i]);
		CHECK(file_size_of(path, &size) == 0);
		expect += size;
	}

	/* A floor of 1, or a retained tail larger than the log, deletes nothing. */
	CHECK(rr_txlog_compact(log, 1, 0, &total) == RR_OK && total == expect);
	CHECK(rr_txlog_first_index(log) == 1 && file_count() == f.n);
	CHECK(rr_txlog_compact(log, 1000, expect, &total) == RR_OK && total == expect);
	CHECK(rr_txlog_first_index(log) == 1 && file_count() == f.n);

	/* The entry at the floor stays: the file that holds it is kept. */
	CHECK(rr_txlog_compact(log, 50, 0, &total) == RR_OK);
	CHECK(rr_txlog_first_index(log) > 1 && rr_txlog_first_index(log) <= 50);
	CHECK(total < expect && check_all(log) == 0);

	/* The newest files that hold the retained bytes stay, even below the floor. */
	uint64_t retain = 3u * SMALL_FILE;

	CHECK(rr_txlog_compact(log, 1000, retain, &total) == RR_OK);
	CHECK(total >= retain && file_count() >= 3 && file_count() < f.n);
	CHECK(rr_txlog_last_index(log) == 100 && check_entry(log, 100) == 0);

	/* A floor of the last index and no tail leaves only the newest file. */
	CHECK(rr_txlog_compact(log, 100, 0, &total) == RR_OK);
	CHECK(file_count() >= 1 && rr_txlog_first_index(log) <= 100 && check_all(log) == 0);
	rr_txlog_close(log);

	CHECK(open_log(kek, SMALL_FILE, &log) == 0 && rr_txlog_last_index(log) == 100);
	CHECK(check_all(log) == 0);
	CHECK(append_n(log, 3, 1) == 0 && rr_txlog_sync(log) == RR_OK && check_all(log) == 0);
	rr_txlog_close(log);
	clean();
	return 0;
}

static int test_oversize_entry(const uint8_t *kek)
{
	rr_txlog_t *log;
	rr_txlog_entry_t e;
	rr_txlog_entry_t out;
	uint64_t first;
	char path[256];
	uint64_t size;

	for (size_t i = 0; i < 5000; i++) {
		big[i] = (uint8_t) (i * 7u);
	}

	/* An entry larger than the file is written alone in its file. */
	clean();
	CHECK(open_log(kek, SMALL_FILE, &log) == 0);
	memset(&e, 0, sizeof(e));
	e.term = 1;
	e.kind = RR_TXLOG_COMMIT;
	e.payload = big;
	e.payload_len = 5000;
	CHECK(rr_txlog_append(log, &e, 1, &first) == RR_OK && first == 1);
	CHECK(append_n(log, 1, 1) == 0);
	CHECK(rr_txlog_sync(log) == RR_OK);
	file_path(path, sizeof(path), 1);
	CHECK(file_size_of(path, &size) == 0 && size > SMALL_FILE);
	CHECK(rr_txlog_read(log, 1, &rbuf, &out) == RR_OK && out.payload_len == 5000);
	CHECK(memcmp(out.payload, big, 5000) == 0);
	rr_txlog_close(log);

	CHECK(open_log(kek, SMALL_FILE, &log) == 0 && rr_txlog_last_index(log) == 2);
	CHECK(rr_txlog_read(log, 1, &rbuf, &out) == RR_OK && out.payload_len == 5000);
	rr_txlog_close(log);
	clean();
	return 0;
}

static int test_torn_new_file(const uint8_t *kek)
{
	static const uint64_t cuts[] = {0, 1, 60, 127};
	firsts_t f;
	rr_txlog_t *log;
	char path[256];

	for (size_t c = 0; c < sizeof(cuts) / sizeof(cuts[0]); c++) {
		clean();
		CHECK(open_log(kek, 1024, &log) == 0);

		for (int i = 0; i < 4; i++) {
			CHECK(append_n(log, 6, 1) == 0);
		}

		CHECK(rr_txlog_sync(log) == RR_OK);
		rr_txlog_close(log);
		list_firsts(&f);
		CHECK(f.n >= 2);

		size_t len;
		uint64_t second = f.v[f.n - 1];

		file_path(path, sizeof(path), second);
		CHECK(load_file(path, &len) == 0);
		CHECK(store_file(path, orig, (size_t) cuts[c]) == 0);
		CHECK(open_log(kek, 1024, &log) == 0);
		CHECK(rr_txlog_last_index(log) == second - 1 && check_all(log) == 0);
		CHECK(file_count() == f.n - 1);
		rr_txlog_close(log);
	}

	/* A new file that was zero filled when the machine stopped. */
	clean();
	CHECK(open_log(kek, 0, &log) == 0);
	rr_txlog_close(log);
	file_path(path, sizeof(path), 1);

	uint8_t zeros[RR_FILE_HEADER_BYTES] = {0};

	CHECK(store_file(path, zeros, sizeof(zeros)) == 0);
	CHECK(open_log(kek, 0, &log) == 0 && rr_txlog_last_index(log) == 0 && file_count() == 0);
	rr_txlog_close(log);

	/* The same, with the full reserved length: the file was made but its header was not synced. */
	clean();
	CHECK(open_log(kek, 0, &log) == 0 && append_n(log, 2, 1) == 0);
	CHECK(rr_txlog_sync(log) == RR_OK);
	rr_txlog_close(log);

	size_t flen;

	CHECK(load_file(path, &flen) == 0);
	memset(orig, 0, RR_FILE_HEADER_BYTES + 100);
	CHECK(store_file(path, orig, flen) == 0);
	CHECK(open_log(kek, 0, &log) == 0 && rr_txlog_last_index(log) == 0 && file_count() == 0);
	rr_txlog_close(log);
	clean();
	return 0;
}

static int test_damage(const uint8_t *kek)
{
	rr_txlog_t *log;
	firsts_t f;
	char path[256];
	size_t len;

	clean();
	CHECK(open_log(kek, 4096, &log) == 0);

	for (int i = 0; i < 5; i++) {
		CHECK(append_n(log, 6, 1) == 0);
	}

	CHECK(rr_txlog_sync(log) == RR_OK);

	uint64_t used = rr_txlog_active_bytes(log);

	rr_txlog_close(log);
	list_firsts(&f);
	CHECK(f.n >= 3);

	/* Damage in an early file is not a torn tail. */
	file_path(path, sizeof(path), f.v[0]);
	CHECK(load_file(path, &len) == 0);
	orig[len / 2] ^= 0x20;
	CHECK(store_file(path, orig, len) == 0);

	rr_txlog_config_t cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.dir = DIR_NAME;
	cfg.group_id = GROUP;
	cfg.file_bytes = 4096;
	cfg.kek = kek;
	CHECK(rr_txlog_open(&cfg, &log) == RR_ERR_CORRUPT);
	orig[len / 2] ^= 0x20;
	CHECK(store_file(path, orig, len) == 0);

	/* Damage in the very last entry is a torn write: that entry goes. */
	file_path(path, sizeof(path), f.v[f.n - 1]);
	CHECK(load_file(path, &len) == 0);
	CHECK(len > used);
	orig[used - 3] ^= 0x01;
	CHECK(store_file(path, orig, len) == 0);
	CHECK(open_log(kek, 4096, &log) == 0 && rr_txlog_last_index(log) == 29);
	CHECK(check_all(log) == 0);
	rr_txlog_close(log);

	/* A missing file in the middle is a gap. */
	file_path(path, sizeof(path), f.v[1]);
	CHECK(rr_file_unlink(path) == RR_OK);
	CHECK(rr_txlog_open(&cfg, &log) == RR_ERR_CORRUPT);

	/* Another group's files. */
	cfg.group_id = GROUP + 1;
	CHECK(rr_txlog_open(&cfg, &log) == RR_ERR_CORRUPT);
	clean();
	return 0;
}

static uint8_t kept[1 << 16];

static rr_status_t open_synced(const uint8_t *kek, uint64_t file_bytes, uint64_t synced,
                               rr_txlog_t **out)
{
	rr_txlog_config_t cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.dir = DIR_NAME;
	cfg.group_id = GROUP;
	cfg.file_bytes = file_bytes;
	cfg.synced_through = synced;
	cfg.kek = kek;
	return rr_txlog_open(&cfg, out);
}

/* The open refuses with no byte changed, then opens one entry lower with the bad entry cut. */
static int refuse_then_cut(const uint8_t *kek, const char *path, uint64_t file_bytes, uint64_t last)
{
	rr_txlog_t *log;
	size_t len;
	size_t kept_len;

	CHECK(load_file(path, &kept_len) == 0);
	memcpy(kept, orig, kept_len);
	CHECK(open_synced(kek, file_bytes, last, &log) == RR_ERR_CORRUPT);
	CHECK(load_file(path, &len) == 0 && len == kept_len && memcmp(orig, kept, len) == 0);
	CHECK(open_synced(kek, file_bytes, last - 1, &log) == RR_OK);
	CHECK(rr_txlog_last_index(log) == last - 1 && check_all(log) == 0);
	rr_txlog_close(log);
	return 0;
}

/* A block length that passes the end of a reserved file is damage when data follows its header. */
static int test_length_past_end(const uint8_t *kek)
{
	rr_txlog_t *log;
	rr_txlog_entry_t e;
	char path[256];
	uint64_t first;
	size_t len;
	size_t kept_len;

	clean();
	CHECK(open_log(kek, 0, &log) == 0);
	CHECK(append_n(log, 9, 1) == 0 && rr_txlog_sync(log) == RR_OK);

	size_t s9 = (size_t) rr_txlog_active_bytes(log);

	CHECK(append_n(log, 5, 1) == 0 && rr_txlog_sync(log) == RR_OK);
	rr_txlog_close(log);
	file_path(path, sizeof(path), 1);
	CHECK(load_file(path, &len) == 0 && len == TEST_FILE);
	memcpy(work, orig, len);

	/* Entries 11 to 14 follow the damaged header of entry 10: nothing is cut. */
	orig[s9 + 2] ^= 0x01;
	CHECK(store_file(path, orig, len) == 0);
	memcpy(kept, orig, len);
	CHECK(open_synced(kek, TEST_FILE, 0, &log) == RR_ERR_CORRUPT);
	CHECK(load_file(path, &kept_len) == 0 && kept_len == len && memcmp(orig, kept, len) == 0);

	/* Only zeros follow the damaged header: it is a torn write. */
	memset(orig + s9 + RR_BLOCK_HEADER_BYTES, 0, len - s9 - RR_BLOCK_HEADER_BYTES);
	CHECK(store_file(path, orig, len) == 0);
	CHECK(open_log(kek, 0, &log) == 0 && rr_txlog_last_index(log) == 9 && check_all(log) == 0);
	rr_txlog_close(log);
	CHECK(tail_is_zero(path, s9) == 0);

	/* A wrong length that ends in the zero tail holds entries 11 to 14: nothing is cut. */
	memcpy(orig, work, len);
	orig[s9 + 1] ^= 0x40;
	CHECK(store_file(path, orig, len) == 0);
	memcpy(kept, orig, len);
	CHECK(open_synced(kek, TEST_FILE, 0, &log) == RR_ERR_CORRUPT);
	CHECK(load_file(path, &kept_len) == 0 && kept_len == len && memcmp(orig, kept, len) == 0);

	/* The same holds for a wrong length that ends at the end of the file. */
	uint32_t to_end = (uint32_t) (len - s9 - RR_BLOCK_HEADER_BYTES);

	if (kek != NULL) {
		to_end -= RR_AEAD_TAG_BYTES;
	}

	memcpy(orig, work, len);
	rr_put_le32(orig + s9, to_end);
	CHECK(store_file(path, orig, len) == 0);
	memcpy(kept, orig, len);
	CHECK(open_synced(kek, TEST_FILE, 0, &log) == RR_ERR_CORRUPT);
	CHECK(load_file(path, &kept_len) == 0 && kept_len == len && memcmp(orig, kept, len) == 0);

	/* A torn block that holds a copy of an older block is still a torn write. */
	clean();
	CHECK(open_log(kek, 0, &log) == 0);
	CHECK(append_n(log, 9, 1) == 0 && rr_txlog_sync(log) == RR_OK);
	s9 = (size_t) rr_txlog_active_bytes(log);
	memset(&e, 0, sizeof(e));
	e.term = 1;
	e.kind = RR_TXLOG_COMMIT;
	e.payload = big;
	e.payload_len = 5000;
	CHECK(rr_txlog_append(log, &e, 1, &first) == RR_OK && rr_txlog_sync(log) == RR_OK);
	rr_txlog_close(log);
	CHECK(load_file(path, &len) == 0);

	size_t older = RR_BLOCK_HEADER_BYTES + rr_get_le32(orig + RR_FILE_HEADER_BYTES);

	if (kek != NULL) {
		older += RR_AEAD_TAG_BYTES;
	}

	CHECK(older < 4000);
	memcpy(orig + s9 + RR_BLOCK_HEADER_BYTES + 8, orig + RR_FILE_HEADER_BYTES, older);
	CHECK(store_file(path, orig, len) == 0);
	CHECK(open_log(kek, 0, &log) == 0 && rr_txlog_last_index(log) == 9 && check_all(log) == 0);
	rr_txlog_close(log);
	CHECK(tail_is_zero(path, s9) == 0);

	/* The first block of a file may pass the reserved size: its torn write is cut. */
	clean();
	CHECK(open_log(kek, SMALL_FILE, &log) == 0);
	memset(&e, 0, sizeof(e));
	e.term = 1;
	e.kind = RR_TXLOG_COMMIT;
	e.payload = big;
	e.payload_len = 5000;
	CHECK(rr_txlog_append(log, &e, 1, &first) == RR_OK && rr_txlog_sync(log) == RR_OK);
	rr_txlog_close(log);
	CHECK(load_file(path, &len) == 0 && len > 3000);
	CHECK(store_file(path, orig, 3000) == 0);
	CHECK(open_log(kek, SMALL_FILE, &log) == 0 && rr_txlog_last_index(log) == 0);
	rr_txlog_close(log);
	clean();
	return 0;
}

/* Damage to an entry at or below synced_through is never taken for a torn write. */
static int test_synced_damage(const uint8_t *kek)
{
	rr_txlog_t *log;
	firsts_t f;
	char path[256];
	size_t len;

	clean();
	CHECK(open_log(kek, 0, &log) == 0 && append_n(log, 9, 1) == 0);
	CHECK(rr_txlog_sync(log) == RR_OK);

	uint64_t s9 = rr_txlog_active_bytes(log);

	CHECK(append_n(log, 1, 1) == 0 && rr_txlog_sync(log) == RR_OK);

	uint64_t used = rr_txlog_active_bytes(log);

	rr_txlog_close(log);
	file_path(path, sizeof(path), 1);
	CHECK(open_synced(kek, TEST_FILE, 10, &log) == RR_OK && rr_txlog_last_index(log) == 10);
	rr_txlog_close(log);
	CHECK(load_file(path, &len) == 0);
	memcpy(work, orig, len);

	/* A bit flip in the CRC or tag of the last entry. */
	orig[used - 3] ^= 0x01;
	CHECK(store_file(path, orig, len) == 0);
	CHECK(refuse_then_cut(kek, path, TEST_FILE, 10) == 0);

	/* The header of the last entry zeroed, its body left. */
	memcpy(orig, work, len);
	memset(orig + s9, 0, RR_BLOCK_HEADER_BYTES);
	CHECK(store_file(path, orig, len) == 0);
	CHECK(refuse_then_cut(kek, path, TEST_FILE, 10) == 0);

	/* A new last file whose header is zero, while it holds synced entries. */
	clean();
	CHECK(open_log(kek, 1024, &log) == 0);

	for (int i = 0; i < 4; i++) {
		CHECK(append_n(log, 6, 1) == 0);
	}

	CHECK(rr_txlog_sync(log) == RR_OK);

	uint64_t last = rr_txlog_last_index(log);

	rr_txlog_close(log);
	list_firsts(&f);
	CHECK(f.n >= 2);

	uint64_t second = f.v[f.n - 1];

	file_path(path, sizeof(path), second);
	CHECK(load_file(path, &len) == 0);
	memset(orig, 0, RR_FILE_HEADER_BYTES);
	CHECK(store_file(path, orig, len) == 0);
	memcpy(kept, orig, len);
	CHECK(open_synced(kek, 1024, last, &log) == RR_ERR_CORRUPT);
	CHECK(open_synced(kek, 1024, second, &log) == RR_ERR_CORRUPT);
	CHECK(load_file(path, &len) == 0 && memcmp(orig, kept, len) == 0);
	CHECK(open_synced(kek, 1024, second - 1, &log) == RR_OK);
	CHECK(rr_txlog_last_index(log) == second - 1 && file_count() == f.n - 1);
	rr_txlog_close(log);
	clean();
	return 0;
}

#define MARK_PATH DIR_NAME "/synced.mta"

static int mark_is(uint64_t want)
{
	uint64_t seq;
	uint64_t index;

	CHECK(rr_txlog_mark_load(DIR_NAME, GROUP, &seq, &index) == RR_OK && index == want);
	return 0;
}

/* The synced mark makes damage to a synced last entry an error when no checkpoint covers it. */
static int test_synced_mark(const uint8_t *kek)
{
	rr_txlog_t *log;
	char path[256];
	size_t len;
	size_t mark_len;

	clean();
	CHECK(open_log(kek, 0, &log) == 0 && rr_txlog_marked_index(log) == 0);
	CHECK(rr_txlog_mark_synced(log, 0) == RR_OK && rr_txlog_marked_index(log) == 0);
	CHECK(mark_is(0) == 0);
	CHECK(append_n(log, 9, 1) == 0 && rr_txlog_sync(log) == RR_OK);
	CHECK(rr_txlog_mark_synced(log, 0) == RR_OK && rr_txlog_marked_index(log) == 9);

	/* An entry past the mark: damage to it is still a torn write. */
	CHECK(append_n(log, 1, 1) == 0 && rr_txlog_sync(log) == RR_OK);

	uint64_t used = rr_txlog_active_bytes(log);

	rr_txlog_close(log);
	file_path(path, sizeof(path), 1);
	CHECK(load_file(path, &len) == 0);
	memcpy(work, orig, len);
	orig[used - 3] ^= 0x01;
	CHECK(store_file(path, orig, len) == 0);
	CHECK(open_synced(kek, TEST_FILE, 0, &log) == RR_OK && rr_txlog_last_index(log) == 9);
	CHECK(rr_txlog_marked_index(log) == 9 && check_all(log) == 0);

	/* The entry at the mark: refused with no byte changed. */
	CHECK(append_n(log, 1, 1) == 0 && rr_txlog_sync(log) == RR_OK);
	CHECK(rr_txlog_mark_synced(log, 0) == RR_OK && rr_txlog_marked_index(log) == 10);
	used = rr_txlog_active_bytes(log);
	rr_txlog_close(log);
	CHECK(mark_is(10) == 0);
	CHECK(load_file(path, &len) == 0);
	memcpy(work, orig, len);
	orig[used - 3] ^= 0x01;
	CHECK(store_file(path, orig, len) == 0);
	memcpy(kept, orig, len);
	CHECK(open_synced(kek, TEST_FILE, 0, &log) == RR_ERR_CORRUPT);
	CHECK(load_file(path, &len) == 0 && memcmp(orig, kept, len) == 0);
	CHECK(store_file(path, work, len) == 0);

	/* The committed index is capped at the synced index, never goes down, and survives a reopen. */
	CHECK(open_synced(kek, TEST_FILE, 0, &log) == RR_OK && rr_txlog_last_index(log) == 10);
	CHECK(rr_txlog_marked_committed(log) == 0 && !rr_txlog_mark_due(log, 0));
	CHECK(rr_txlog_mark_due(log, 4) && rr_txlog_mark_synced(log, 4) == RR_OK);
	CHECK(rr_txlog_marked_index(log) == 10 && rr_txlog_marked_committed(log) == 4);
	CHECK(!rr_txlog_mark_due(log, 3) && rr_txlog_mark_synced(log, 3) == RR_OK);
	CHECK(rr_txlog_marked_committed(log) == 4);
	CHECK(rr_txlog_mark_synced(log, 99) == RR_OK && rr_txlog_marked_committed(log) == 10);
	CHECK(!rr_txlog_mark_due(log, 99));
	rr_txlog_close(log);
	CHECK(open_synced(kek, TEST_FILE, 0, &log) == RR_OK && rr_txlog_marked_committed(log) == 10);

	/* After a restart the caller knows less than the mark: a new sync keeps the mark's index. */
	CHECK(append_n(log, 1, 1) == 0 && rr_txlog_sync(log) == RR_OK);
	CHECK(rr_txlog_mark_synced(log, 2) == RR_OK && rr_txlog_marked_index(log) == 11);
	CHECK(rr_txlog_marked_committed(log) == 10);

	/* A cut below the mark writes it down first, its committed index too. */
	CHECK(rr_txlog_truncate_suffix(log, 8) == RR_OK && rr_txlog_marked_index(log) == 7);
	CHECK(rr_txlog_marked_committed(log) == 7);
	CHECK(mark_is(7) == 0);
	CHECK(rr_txlog_sync(log) == RR_OK && rr_txlog_mark_synced(log, 0) == RR_OK);
	CHECK(rr_txlog_marked_index(log) == 7);
	CHECK(append_n(log, 2, 2) == 0 && rr_txlog_sync(log) == RR_OK);
	CHECK(rr_txlog_mark_synced(log, 0) == RR_OK && mark_is(9) == 0);
	rr_txlog_close(log);

	/* A torn newest slot falls back to the older one. */
	CHECK(load_file(MARK_PATH, &mark_len) == 0 && mark_len == RR_SYNCED_MARK_FILE_BYTES);

	uint64_t seq;
	uint64_t index;

	CHECK(rr_txlog_mark_load(DIR_NAME, GROUP, &seq, &index) == RR_OK);

	size_t newest = (size_t) (seq % RR_SYNCED_MARK_SLOTS) * RR_SYNCED_MARK_SLOT_BYTES;

	memcpy(work, orig, mark_len);
	orig[newest + 5] ^= 0x04;
	CHECK(store_file(MARK_PATH, orig, mark_len) == 0);
	CHECK(rr_txlog_mark_load(DIR_NAME, GROUP, &seq, &index) == RR_OK && index == 7);

	/* Both slots damaged, or a mark of another group, stop the open. */
	orig[RR_SYNCED_MARK_SLOT_BYTES - newest + 9] ^= 0x04;
	CHECK(store_file(MARK_PATH, orig, mark_len) == 0);
	CHECK(open_synced(kek, TEST_FILE, 0, &log) == RR_ERR_CORRUPT);
	CHECK(store_file(MARK_PATH, work, mark_len) == 0);
	CHECK(rr_txlog_mark_load(DIR_NAME, GROUP + 1, &seq, &index) == RR_ERR_CORRUPT);

	/* A log that ends below its mark lost synced entries. */
	CHECK(rr_file_unlink(path) == RR_OK);
	CHECK(open_synced(kek, TEST_FILE, 0, &log) == RR_ERR_CORRUPT);
	clean();
	return 0;
}

#ifdef RR_TEST_HOOKS
static uint8_t before[1 << 16];

/* An OpenSSL failure while a block is opened fails the open and changes no byte of the log. */
static int test_openssl_failure(const uint8_t *kek)
{
	rr_txlog_t *log;
	rr_txlog_config_t cfg;
	firsts_t f;
	char path[256];
	size_t len;
	size_t before_len;

	clean();
	CHECK(open_log(kek, 0, &log) == 0);

	for (int i = 0; i < 3; i++) {
		CHECK(append_n(log, 1, 1) == 0 && rr_txlog_sync(log) == RR_OK);
	}

	rr_txlog_close(log);
	list_firsts(&f);
	CHECK(f.n == 1);
	file_path(path, sizeof(path), f.v[0]);
	CHECK(load_file(path, &before_len) == 0);
	memcpy(before, orig, before_len);

	memset(&cfg, 0, sizeof(cfg));
	cfg.dir = DIR_NAME;
	cfg.group_id = GROUP;
	cfg.file_bytes = TEST_FILE;
	cfg.kek = kek;

	for (unsigned nth = 3; nth >= 2; nth--) {
		rr_storage_test_fail_block_open(nth);
		CHECK(rr_txlog_open(&cfg, &log) == RR_ERR_CRYPTO);
		rr_storage_test_fail_block_open(0);
		CHECK(load_file(path, &len) == 0 && len == before_len);
		CHECK(memcmp(orig, before, len) == 0);
	}

	CHECK(open_log(kek, 0, &log) == 0 && rr_txlog_last_index(log) == 3);
	CHECK(check_all(log) == 0);
	rr_txlog_close(log);
	clean();
	return 0;
}
#endif

static int test_stray_files(void)
{
	rr_txlog_t *log;
	char path[256];

	clean();
	CHECK(open_log(NULL, 0, &log) == 0 && append_n(log, 3, 1) == 0);
	CHECK(rr_txlog_sync(log) == RR_OK);
	rr_txlog_close(log);
	snprintf(path, sizeof(path), "%s/notes.txt", DIR_NAME);
	CHECK(store_file(path, (const uint8_t *) "x", 1) == 0);
	file_path(path, sizeof(path), 1);
	strcat(path, ".tmp");
	CHECK(store_file(path, (const uint8_t *) "x", 1) == 0);
	CHECK(open_log(NULL, 0, &log) == 0 && rr_txlog_last_index(log) == 3);
	rr_txlog_close(log);
	clean();
	return 0;
}

static int test_keys(void)
{
	rr_txlog_t *log;
	rr_txlog_config_t cfg;

	clean();
	CHECK(open_log(kek_a, 0, &log) == 0 && append_n(log, 3, 1) == 0);
	CHECK(rr_txlog_sync(log) == RR_OK);
	rr_txlog_close(log);

	memset(&cfg, 0, sizeof(cfg));
	cfg.dir = DIR_NAME;
	cfg.group_id = GROUP;
	cfg.kek = kek_b;
	CHECK(rr_txlog_open(&cfg, &log) == RR_ERR_CRYPTO);
	cfg.kek = NULL;
	CHECK(rr_txlog_open(&cfg, &log) == RR_ERR_INVALID);
	clean();

	CHECK(open_log(NULL, 0, &log) == 0 && append_n(log, 3, 1) == 0);
	CHECK(rr_txlog_sync(log) == RR_OK);
	rr_txlog_close(log);
	cfg.kek = kek_a;
	CHECK(rr_txlog_open(&cfg, &log) == RR_ERR_INVALID);
	clean();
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

static int test_no_plaintext_leak(const uint8_t *kek)
{
	static const char marker[] = "TOP-SECRET-PAYLOAD-MARKER";
	rr_txlog_t *log;
	rr_txlog_entry_t e;
	uint64_t first;
	char path[256];
	size_t len;

	clean();
	CHECK(open_log(kek, 0, &log) == 0);
	memset(&e, 0, sizeof(e));
	e.term = 1;
	e.kind = RR_TXLOG_COMMIT;
	e.payload = (const uint8_t *) marker;
	e.payload_len = (uint32_t) strlen(marker);
	CHECK(rr_txlog_append(log, &e, 1, &first) == RR_OK && rr_txlog_sync(log) == RR_OK);
	rr_txlog_close(log);
	file_path(path, sizeof(path), 1);
	CHECK(load_file(path, &len) == 0);
	CHECK(contains(orig, len, marker, strlen(marker)) == (kek == NULL));
	clean();
	return 0;
}

static int test_invalid_appends(void)
{
	rr_txlog_t *log;
	rr_txlog_entry_t e[2];
	uint64_t first;
	static const uint8_t byte = 1;

	clean();
	CHECK(open_log(NULL, 0, &log) == 0 && append_n(log, 3, 5) == 0);

	memset(e, 0, sizeof(e));
	e[0].term = 5;
	e[0].kind = RR_TXLOG_COMMIT;
	e[1] = e[0];

	CHECK(rr_txlog_append(log, e, 0, &first) == RR_ERR_INVALID);
	CHECK(rr_txlog_append(log, NULL, 1, &first) == RR_ERR_INVALID);

	e[1].term = 4;
	CHECK(rr_txlog_append(log, e, 2, &first) == RR_ERR_INVALID);
	e[1].term = 6;
	e[0].term = 4;
	CHECK(rr_txlog_append(log, e, 2, &first) == RR_ERR_INVALID);
	e[0].term = 0;
	CHECK(rr_txlog_append(log, e, 1, &first) == RR_ERR_INVALID);
	e[0].term = 5;
	e[0].kind = 0;
	CHECK(rr_txlog_append(log, e, 1, &first) == RR_ERR_INVALID);
	e[0].kind = RR_TXLOG_FOUNDING_LIST + 1;
	CHECK(rr_txlog_append(log, e, 1, &first) == RR_ERR_INVALID);
	e[0].kind = RR_TXLOG_COMMIT;
	e[0].payload_len = RR_TXLOG_ENTRY_MAX_BYTES + 1;
	e[0].payload = &byte;
	CHECK(rr_txlog_append(log, e, 1, &first) == RR_ERR_INVALID);
	e[0].payload_len = 1;
	e[0].payload = NULL;
	CHECK(rr_txlog_append(log, e, 1, &first) == RR_ERR_INVALID);

	/* Nothing was written, and the log still works. */
	CHECK(rr_txlog_last_index(log) == 3 && check_all(log) == 0);
	CHECK(append_n(log, 2, 5) == 0 && rr_txlog_last_index(log) == 5);
	rr_txlog_close(log);
	clean();
	return 0;
}

/* The size from the block header alone is the payload size, with or without encryption. */
static int test_payload_at_least(const uint8_t *kek)
{
	rr_txlog_t *log;
	uint64_t bytes = 1;

	clean();
	CHECK(open_log(kek, 0, &log) == 0 && append_n(log, 6, 1) == 0);

	for (uint64_t i = 1; i <= 6; i++) {
		CHECK(rr_txlog_payload_at_least(log, i, &bytes) == RR_OK);
		CHECK(bytes == plen(i, 1));
	}

	CHECK(rr_txlog_payload_at_least(log, 7, &bytes) == RR_ERR_NOT_FOUND);
	CHECK(rr_txlog_payload_at_least(log, 0, &bytes) == RR_ERR_NOT_FOUND);
	rr_txlog_close(log);
	return 0;
}

static int test_largest_entry(const uint8_t *kek)
{
	rr_txlog_t *log;
	rr_txlog_entry_t e[2];
	rr_txlog_entry_t out;
	uint64_t first;

	for (size_t i = 0; i < sizeof(big); i++) {
		big[i] = (uint8_t) (i * 13u);
	}

	clean();
	CHECK(open_log(kek, 0, &log) == 0);
	memset(e, 0, sizeof(e));
	e[0].term = 1;
	e[0].kind = RR_TXLOG_PREPARE;
	e[0].payload = big;
	e[0].payload_len = RR_TXLOG_ENTRY_MAX_BYTES;
	e[1].term = 1;
	e[1].kind = RR_TXLOG_COMMIT;
	e[1].payload = big;
	e[1].payload_len = 10;
	CHECK(rr_txlog_append(log, e, 2, &first) == RR_OK && first == 1);
	CHECK(rr_txlog_sync(log) == RR_OK);
	rr_txlog_close(log);

	CHECK(open_log(kek, 0, &log) == 0 && rr_txlog_last_index(log) == 2);
	CHECK(rr_txlog_read(log, 1, &rbuf, &out) == RR_OK &&
	      out.payload_len == RR_TXLOG_ENTRY_MAX_BYTES);
	CHECK(memcmp(out.payload, big, out.payload_len) == 0);
	CHECK(rr_txlog_read(log, 2, &rbuf, &out) == RR_OK && out.payload_len == 10);
	CHECK(memcmp(out.payload, big, 10) == 0);
	rr_txlog_close(log);
	clean();
	return 0;
}

static int install_at(const uint8_t *kek, uint64_t file_bytes, uint64_t index, uint64_t term)
{
	rr_txlog_config_t cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.dir = DIR_NAME;
	cfg.group_id = GROUP;
	cfg.file_bytes = file_bytes != 0 ? file_bytes : TEST_FILE;
	cfg.kek = kek;
	return (int) rr_txlog_install(&cfg, index, term);
}

/* A log that a snapshot started: empty, first index X + 1, the term of X before any entry. */
static int test_install(const uint8_t *kek)
{
	rr_txlog_t *log;
	rr_txlog_entry_t e;
	firsts_t f;
	char path[256];
	size_t len;

	clean();
	CHECK(install_at(kek, 0, 0, 5) == RR_ERR_INVALID &&
	      install_at(kek, 0, 100, 0) == RR_ERR_INVALID);
	CHECK(install_at(kek, 0, 100, 5) == RR_OK);
	list_firsts(&f);
	CHECK(f.n == 1 && f.v[0] == 101);

	/* The state is the same after an open, and before and after a restart. */
	for (int round = 0; round < 2; round++) {
		CHECK(open_log(kek, 0, &log) == 0);
		CHECK(rr_txlog_first_index(log) == 101 && rr_txlog_last_index(log) == 100);
		CHECK(rr_txlog_last_term(log) == 5 && rr_txlog_synced_index(log) == 100);
		CHECK(rr_txlog_base_term(log) == 5);
		CHECK(rr_txlog_read(log, 100, &rbuf, &e) == RR_ERR_NOT_FOUND);
		CHECK(rr_txlog_read(log, 101, &rbuf, &e) == RR_ERR_NOT_FOUND);
		rr_txlog_close(log);
	}

	/* The term of X is a floor, and the entries continue at X + 1. */
	CHECK(open_log(kek, 0, &log) == 0);
	{
		rr_txlog_entry_t low = {.term = 4, .kind = RR_TXLOG_NOOP};
		uint64_t first = 0;

		CHECK(rr_txlog_append(log, &low, 1, &first) == RR_ERR_INVALID);
	}
	CHECK(append_n(log, 3, 5) == 0 && append_n(log, 2, 6) == 0 && rr_txlog_sync(log) == RR_OK);
	CHECK(rr_txlog_first_index(log) == 101 && rr_txlog_last_index(log) == 105);
	CHECK(check_all(log) == 0);
	rr_txlog_close(log);
	CHECK(open_log(kek, 0, &log) == 0);
	CHECK(rr_txlog_first_index(log) == 101 && rr_txlog_last_index(log) == 105);
	CHECK(rr_txlog_last_term(log) == 6 && check_all(log) == 0 && rr_txlog_base_term(log) == 5);
	rr_txlog_close(log);

	/* A folder that holds a log refuses an install and keeps its files. */
	CHECK(install_at(kek, 0, 200, 9) == RR_ERR_CONFLICT);
	list_firsts(&f);
	CHECK(f.n == 1 && f.v[0] == 101);

	/* Several files: only the first has the base term, and a restart keeps the chain. */
	clean();
	CHECK(install_at(kek, SMALL_FILE, 40, 3) == RR_OK);
	CHECK(open_log(kek, SMALL_FILE, &log) == 0);

	for (int i = 0; i < 12; i++) {
		CHECK(append_n(log, 4, 3) == 0);
	}

	CHECK(rr_txlog_sync(log) == RR_OK);
	rr_txlog_close(log);
	list_firsts(&f);
	CHECK(f.n > 2 && f.v[0] == 41);
	CHECK(open_log(kek, SMALL_FILE, &log) == 0);
	CHECK(rr_txlog_first_index(log) == 41 && rr_txlog_last_index(log) == 88);
	CHECK(rr_txlog_last_term(log) == 3 && check_all(log) == 0);
	rr_txlog_close(log);

	/* A crash while the file was made leaves a zero header: the file goes, the log is empty. */
	clean();
	CHECK(install_at(kek, 0, 100, 5) == RR_OK);
	file_path(path, sizeof(path), 101);
	memset(work, 0, RR_FILE_HEADER_BYTES);
	CHECK(store_file(path, work, RR_FILE_HEADER_BYTES) == 0);
	CHECK(open_log(kek, 0, &log) == 0);
	CHECK(rr_txlog_first_index(log) == 1 && rr_txlog_last_index(log) == 0);
	CHECK(rr_txlog_last_term(log) == 0 && file_count() == 0);
	rr_txlog_close(log);

	/* A damaged header is refused, and the term is covered by its CRC. */
	clean();
	CHECK(install_at(kek, 0, 100, 5) == RR_OK);
	file_path(path, sizeof(path), 101);
	CHECK(load_file(path, &len) == 0);
	orig[96] ^= 0x01;
	CHECK(store_file(path, orig, len) == 0);
	{
		rr_txlog_config_t cfg = {
		    .dir = DIR_NAME, .group_id = GROUP, .file_bytes = TEST_FILE, .kek = kek};

		CHECK(rr_txlog_open(&cfg, &log) == RR_ERR_CORRUPT);
	}

	clean();
	return 0;
}

#ifdef RR_TEST_HOOKS
static rr_status_t append_status(rr_txlog_t *log, int n, uint64_t term)
{
	rr_txlog_entry_t e[BATCH_MAX];
	uint64_t first = 0;
	uint64_t next = rr_txlog_last_index(log) + 1;

	for (int i = 0; i < n; i++) {
		uint64_t idx = next + (uint64_t) i;

		memset(&e[i], 0, sizeof(e[i]));
		e[i].term = term;
		e[i].kind = kind_of(idx);
		e[i].payload = store[i];
		e[i].payload_len = plen(idx, term);

		for (uint32_t j = 0; j < e[i].payload_len; j++) {
			store[i][j] = pbyte(idx, term, j);
		}
	}

	return rr_txlog_append(log, e, (size_t) n, &first);
}

static int test_disk_full(const uint8_t *kek)
{
	rr_txlog_t *log;
	char path[256];

	/* The first file of an empty log. */
	clean();
	CHECK(open_log(kek, SMALL_FILE, &log) == 0);
	rr_storage_test_txlog_full(log, true);
	CHECK(append_status(log, 1, 1) == RR_ERR_NOSPACE && file_count() == 0);
	CHECK(rr_txlog_last_index(log) == 0 && append_status(log, 1, 1) == RR_ERR_NOSPACE);
	rr_storage_test_txlog_full(log, false);
	CHECK(append_n(log, 1, 1) == 0 && rr_txlog_sync(log) == RR_OK);

	/* A roll: the append that needs a new file fails and changes nothing, the next one works. */
	rr_storage_test_txlog_full(log, true);

	rr_status_t st = RR_OK;
	uint64_t last = 0;
	size_t files = 0;

	for (int i = 0; i < 20 && st == RR_OK; i++) {
		last = rr_txlog_last_index(log);
		files = file_count();
		st = append_status(log, 1, 2);
	}

	CHECK(st == RR_ERR_NOSPACE && rr_txlog_last_index(log) == last && file_count() == files);
	file_path(path, sizeof(path), last + 1);

	rr_file_t gone;

	CHECK(rr_file_open(path, RR_FILE_READ, &gone) != RR_OK);
	CHECK(append_status(log, 1, 2) == RR_ERR_NOSPACE);
	CHECK(rr_txlog_sync(log) == RR_OK && rr_txlog_synced_index(log) == last);
	CHECK(check_all(log) == 0);
	rr_storage_test_txlog_full(log, false);
	CHECK(append_n(log, 1, 2) == 0 && rr_txlog_sync(log) == RR_OK);
	CHECK(rr_txlog_last_index(log) == last + 1 && file_count() == files + 1);
	rr_txlog_close(log);
	CHECK(open_log(kek, SMALL_FILE, &log) == 0);
	CHECK(rr_txlog_last_index(log) == last + 1 && check_all(log) == 0);

	/* Entries written before the roll in the same append: the log is unusable. */
	rr_storage_test_txlog_full(log, true);
	last = rr_txlog_last_index(log);
	st = append_status(log, BATCH_MAX, 3);
	CHECK(st == RR_ERR_NOSPACE && rr_txlog_last_index(log) > last);
	CHECK(append_status(log, 1, 3) == RR_ERR_IO);
	rr_txlog_close(log);
	clean();
	return 0;
}
#endif

int main(void)
{
	CHECK(rr_crypto_random(kek_a, sizeof(kek_a)) == RR_OK);
	CHECK(rr_crypto_random(kek_b, sizeof(kek_b)) == RR_OK);

	const uint8_t *modes[2] = {NULL, kek_a};

	for (int i = 0; i < 2; i++) {
		const uint8_t *k = modes[i];

		if (test_basic(k) != 0 || test_rolling_and_drop(k) != 0 || test_truncate(k) != 0 ||
		    test_torn_tail(k) != 0 || test_prealloc(k) != 0 || test_oversize_entry(k) != 0 ||
		    test_compact(k) != 0 || test_torn_new_file(k) != 0 || test_damage(k) != 0 ||
		    test_length_past_end(k) != 0 || test_synced_damage(k) != 0 ||
		    test_synced_mark(k) != 0 || test_no_plaintext_leak(k) != 0 ||
		    test_largest_entry(k) != 0 || test_install(k) != 0 || test_payload_at_least(k) != 0) {
			return 1;
		}
	}

	if (test_stray_files() != 0 || test_keys() != 0 || test_invalid_appends() != 0) {
		return 1;
	}

#ifdef RR_TEST_HOOKS
	if (test_openssl_failure(kek_a) != 0 || test_disk_full(NULL) != 0 ||
	    test_disk_full(kek_a) != 0 || test_truncate_synced(NULL) != 0 ||
	    test_truncate_synced(kek_a) != 0) {
		return 1;
	}
#endif

	rr_txlog_buf_free(&rbuf);
	puts("txlog: ok");
	return 0;
}
