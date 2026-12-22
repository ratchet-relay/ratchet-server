/* SPDX-License-Identifier: AGPL-3.0-only */

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/format/txn_payload.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/segment_files.h"
#include "ratchet/storage/topic_reader.h"
#include "ratchet/storage/txlog.h"
#include "rr_bench.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define FIXTURE "test_commit_apply.fx"
#define WORK "test_commit_apply.work"
#define MESSAGE_BYTES 1000u
#define SEED 9u
#define PARTS 3u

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

static void rm_dir(const char *dir)
{
	char base[256];

	snprintf(base, sizeof(base), "%s", dir);

	if (rr_dir_list(dir, rm_visit, base) == RR_OK) {
		rr_dir_remove(dir);
	}
}

static int make_fixture(bool encryption)
{
	bench_fixture_t f;

	rm_dir(FIXTURE);
	bench_fixture_defaults(&f);
	f.dir = FIXTURE;
	f.seed = SEED;
	f.data_bytes = 1000u * MESSAGE_BYTES;
	f.message_bytes = MESSAGE_BYTES;
	f.partitions = PARTS;
	f.segment_bytes = 16u << 20;
	f.encryption = encryption;
	CHECK(bench_fixture_build(&f) == RR_OK);
	return 0;
}

/* The segments that apply wrote hold the messages of the seed, in order. */
static int read_back(uint64_t total, bool encryption)
{
	static uint8_t want[MESSAGE_BYTES];
	char kek_path[] = FIXTURE "/kek.key";
	uint8_t kek[RR_KEY_BYTES];
	uint8_t id[RR_IDEM_KEY_BYTES];
	rr_topic_reader_t *r = NULL;
	rr_topic_msg_t m;
	bool got = false;

	CHECK(!encryption || rr_crypto_load_kek(kek_path, kek) == RR_OK);
	CHECK(rr_topic_reader_open(WORK "/topics/" BENCH_FIXTURE_TOPIC, PARTS, encryption ? kek : NULL,
	                           1, &r) == RR_OK);

	for (uint64_t i = 0; i < total; i++) {
		CHECK(rr_topic_reader_next(r, UINT64_MAX, &m, &got) == RR_OK && got);
		bench_data_id(SEED, i, id);
		bench_data_value(SEED, i, want, sizeof(want));
		CHECK(m.topic_seq == i + 1u && memcmp(m.idem_key, id, sizeof(id)) == 0);
		CHECK(m.value_len == sizeof(want) && memcmp(m.value, want, sizeof(want)) == 0);
	}

	CHECK(rr_topic_reader_next(r, UINT64_MAX, &m, &got) == RR_OK && !got);
	rr_topic_reader_close(r);
	return 0;
}

static int test_apply(bool encryption)
{
	bench_apply_t a = {.fixture = FIXTURE, .dir = WORK};
	bench_report_t r;

	CHECK(make_fixture(encryption) == 0);
	rm_dir(WORK);
	CHECK(bench_apply_run(&a, &r) == RR_OK);
	CHECK(r.messages == 1000 && r.transactions == 10);
	CHECK(r.io.read_calls == 0 && r.io.sync_calls == PARTS);
	CHECK(r.io.write_calls >= r.transactions && r.io.write_bytes > r.messages * MESSAGE_BYTES);
	CHECK(r.elapsed_us > 0 && r.latency.count == 0);
	CHECK(read_back(1000, encryption) == 0);

	/* The fixture is unchanged: a second run gives the same exact counts. */
	bench_report_t again;

	rm_dir(WORK);
	CHECK(bench_apply_run(&a, &again) == RR_OK);
	CHECK(again.messages == r.messages && again.allocs == r.allocs);
	CHECK(again.alloc_bytes == r.alloc_bytes && memcmp(&again.io, &r.io, sizeof(r.io)) == 0);

	/* Writer threads write the same messages; their reads of the log entry are the bench's own. */
	for (uint32_t writers = 1; writers <= 3; writers += 2) {
		bench_report_t wr;

		a.writers = writers;
		rm_dir(WORK);
		CHECK(bench_apply_run(&a, &wr) == RR_OK);
		CHECK(wr.messages == r.messages && wr.transactions == r.transactions);
		CHECK(memcmp(&wr.io, &r.io, sizeof(r.io)) == 0);
		CHECK(read_back(1000, encryption) == 0);
	}

	/* A store that reads every entry from the log again stores the same messages. */
	for (uint32_t writers = 0; writers <= 2; writers += 2) {
		bench_report_t cold;

		a.writers = writers;
		a.cold = true;
		rm_dir(WORK);
		CHECK(bench_apply_run(&a, &cold) == RR_OK);
		CHECK(cold.messages == r.messages && cold.transactions == r.transactions);
		CHECK(cold.cold_entries == r.transactions && cold.cold_episodes >= 1);
		CHECK(cold.io.write_bytes == r.io.write_bytes && cold.io.read_calls > 0);
		CHECK(read_back(1000, encryption) == 0);
		a.cold = false;
	}

	/* 200 transactions: the 64 read buffers wrap while the writers may still hold them. */
	bench_fixture_t f;
	bench_report_t wrap;

	rm_dir(FIXTURE);
	bench_fixture_defaults(&f);
	f.dir = FIXTURE;
	f.seed = SEED;
	f.data_bytes = 1000u * MESSAGE_BYTES;
	f.message_bytes = MESSAGE_BYTES;
	f.partitions = PARTS;
	f.segment_bytes = 16u << 20;
	f.encryption = encryption;
	f.batch = 5;
	CHECK(bench_fixture_build(&f) == RR_OK);
	a.writers = 0;
	rm_dir(WORK);
	CHECK(bench_apply_run(&a, &r) == RR_OK && r.transactions == 200);
	a.writers = 3;
	rm_dir(WORK);
	CHECK(bench_apply_run(&a, &wrap) == RR_OK && wrap.transactions == 200);
	CHECK(memcmp(&wrap.io, &r.io, sizeof(r.io)) == 0);
	CHECK(read_back(1000, encryption) == 0);
	CHECK(make_fixture(encryption) == 0);
	a.writers = 0;

	/* A count stops at the end of the transaction that reaches it. */
	a.count = 150;
	rm_dir(WORK);
	CHECK(bench_apply_run(&a, &r) == RR_OK && r.messages == 200 && r.transactions == 2);
	rm_dir(WORK);
	return 0;
}

/* Files of one partition: more than one, and each closed one is full. Adds its rolls. */
static int count_rolls(uint32_t part, uint64_t segment_bytes, uint64_t *rolls)
{
	char path[RR_SEGMENT_DIR_BYTES];
	uint64_t *bases = NULL;
	size_t files = 0;

	CHECK(rr_segment_list(WORK "/topics/" BENCH_FIXTURE_TOPIC, part, &bases, &files) == RR_OK);

	for (size_t i = 0; i + 1u < files; i++) {
		rr_file_t f;
		uint64_t size = 0;

		CHECK(rr_segment_file_path(WORK "/topics/" BENCH_FIXTURE_TOPIC, part, bases[i], path,
		                           sizeof(path)) == RR_OK);
		CHECK(rr_file_open(path, RR_FILE_READ, &f) == RR_OK);
		CHECK(rr_file_size(&f, &size) == RR_OK && size >= segment_bytes);
		rr_file_close(&f);
	}

	rr_free(bases);
	CHECK(files > 1u);
	*rolls += files - 1u;
	return 0;
}

/* The topic has the fixture's segment size: files roll, and each roll syncs a file and a folder. */
static int test_apply_rolls(bool encryption)
{
	bench_apply_t a = {.fixture = FIXTURE, .dir = WORK};
	bench_manifest_t m;
	bench_report_t r;
	uint64_t rolls = 0;

	CHECK(make_fixture(encryption) == 0);
	CHECK(bench_manifest_load(FIXTURE, &m) == RR_OK);
	m.f.dir = FIXTURE;
	m.f.segment_bytes = 64u << 10;
	CHECK(bench_manifest_write(&m) == RR_OK);
	rm_dir(WORK);
	CHECK(bench_apply_run(&a, &r) == RR_OK && r.messages == 1000);

	for (uint32_t p = 0; p < PARTS; p++) {
		CHECK(count_rolls(p, m.f.segment_bytes, &rolls) == 0);
	}

	CHECK(r.io.sync_calls == 2u * rolls + PARTS);
	CHECK(read_back(1000, encryption) == 0);

	/* Rolls on writer threads: the same files, writes and syncs. */
	bench_report_t wr;

	a.writers = 3;
	rm_dir(WORK);
	CHECK(bench_apply_run(&a, &wr) == RR_OK && wr.messages == 1000);
	CHECK(memcmp(&wr.io, &r.io, sizeof(r.io)) == 0);
	CHECK(read_back(1000, encryption) == 0);
	rm_dir(WORK);
	return 0;
}

static int test_commit(void)
{
	static bench_report_t r;
	bench_commit_t c;
	rr_txlog_t *log = NULL;
	rr_txlog_buf_t buf = {0};
	rr_txlog_entry_t e;
	rr_txn_reader_t reader;
	rr_txn_msg_t m;
	uint8_t id[RR_IDEM_KEY_BYTES];

	bench_commit_defaults(&c);
	c.dir = WORK;
	c.count = 1000;
	c.encryption = false;
	rm_dir(WORK);
	CHECK(bench_commit_run(&c, &r) == RR_OK);
	CHECK(r.messages == 1000 && r.transactions == 10);
	CHECK(r.latency.count == r.transactions && r.latency.overflow == 0);
	CHECK(r.latency.min <= r.latency.max && r.latency.sum <= r.elapsed_us);

	/* One sync per transaction, and one of the new log folder with the first. */
	CHECK(r.io.sync_calls == r.transactions + 1u && r.io.read_calls == 0);

	rr_txlog_config_t lc = {.dir = WORK "/txlog", .group_id = RR_GROUP_DEFAULT_ID};

	CHECK(rr_txlog_open(&lc, &log) == RR_OK && rr_txlog_last_index(log) == 10);
	CHECK(rr_txlog_read(log, 10, &buf, &e) == RR_OK && e.kind == RR_TXLOG_COMMIT);
	CHECK(rr_txn_reader_open(e.payload, e.payload_len, &reader) == RR_OK);
	CHECK(reader.msg_count == 100 && rr_txn_reader_next(&reader, &m) == RR_OK);
	bench_data_id(c.seed, 900, id);
	CHECK(memcmp(m.rec.idem_key, id, sizeof(id)) == 0 && m.rec.value_len == c.message_bytes);
	rr_txlog_buf_free(&buf);
	rr_txlog_close(log);

	c.fsync = false;
	rm_dir(WORK);
	CHECK(bench_commit_run(&c, &r) == RR_OK && r.io.sync_calls == 0);
	CHECK(bench_commit_run(&c, &r) == RR_ERR_EXISTS);
	rm_dir(WORK);
	return 0;
}

/* The number after key in line. False when there is none or it does not fit in 64 bits. */
static bool field_u64(const char *line, const char *key, uint64_t *out)
{
	const char *at = strstr(line, key);

	if (at == NULL) {
		return false;
	}

	char *end = NULL;
	const char *digits = at + strlen(key);

	errno = 0;

	unsigned long long v = strtoull(digits, &end, 10);

	if (errno != 0 || end == digits || *digits < '0' || *digits > '9') {
		return false;
	}

	*out = (uint64_t) v;
	return true;
}

/* Interval lines of 1 us: nearly every transaction ends one, and their counts add up. */
static int test_commit_interval(void)
{
	static bench_report_t r;
	bench_commit_t c;
	char line[256];
	uint64_t last_ms = 0;
	uint64_t total = 0;
	int lines = 0;
	FILE *f = tmpfile();

	CHECK(f != NULL);
	bench_commit_defaults(&c);
	c.dir = WORK;
	c.count = 200;
	c.batch = 2;
	c.encryption = false;
	c.interval_us = 1;
	c.interval_out = f;
	rm_dir(WORK);
	CHECK(bench_commit_run(&c, &r) == RR_OK && r.transactions == 100);
	CHECK(fseek(f, 0, SEEK_SET) == 0);

	while (fgets(line, sizeof(line), f) != NULL) {
		uint64_t t_ms = 0;
		uint64_t count = 0;

		CHECK(field_u64(line, "{\"t_ms\": ", &t_ms) && field_u64(line, ", \"count\": ", &count));
		CHECK(strstr(line, ", \"errors\": 0, ") != NULL);
		CHECK(t_ms >= last_ms && count > 0);
		last_ms = t_ms;
		total += count;
		lines++;
	}

	CHECK(lines >= 3 && total == r.transactions);
	fclose(f);
	rm_dir(WORK);
	return 0;
}

static int write_text(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");

	CHECK(f != NULL && fputs(text, f) >= 0 && fclose(f) == 0);
	return 0;
}

/* The good manifest with one line replaced (or one added when from is ""), then loaded. */
static int load_changed(const char *good, const char *from, const char *to, rr_status_t want)
{
	char text[2048];
	char path[] = FIXTURE "/" BENCH_FIXTURE_MANIFEST;
	bench_manifest_t m;
	const char *at = from[0] == '\0' ? good + strlen(good) : strstr(good, from);

	CHECK(at != NULL);
	snprintf(text, sizeof(text), "%.*s%s%s", (int) (at - good), good, to, at + strlen(from));
	CHECK(write_text(path, text) == 0);
	CHECK(bench_manifest_load(FIXTURE, &m) == want);
	return 0;
}

static int test_manifest(void)
{
	char good[2048];
	char path[] = FIXTURE "/" BENCH_FIXTURE_MANIFEST;
	bench_manifest_t m;
	FILE *f = NULL;
	size_t n = 0;

	CHECK(make_fixture(false) == 0);
	CHECK(bench_manifest_load(FIXTURE, &m) == RR_OK);
	CHECK(m.messages == 1000 && m.f.partitions == PARTS && m.f.seed == SEED && m.topic_id > 0);
	CHECK(m.f.message_bytes == MESSAGE_BYTES && !m.f.encryption && m.f.batch == 100);

	f = fopen(path, "r");
	CHECK(f != NULL);
	n = fread(good, 1, sizeof(good) - 1u, f);
	CHECK(fclose(f) == 0 && n > 0);
	good[n] = '\0';

	CHECK(load_changed(good, "", "", RR_OK) == 0);
	CHECK(load_changed(good, "version = 1\n", "version = 2\n", RR_ERR_CORRUPT) == 0);
	CHECK(load_changed(good, "", "seed = 3\n", RR_ERR_CORRUPT) == 0);
	CHECK(load_changed(good, "", "colour = red\n", RR_ERR_CORRUPT) == 0);
	CHECK(load_changed(good, "batch = 100\n", "", RR_ERR_CORRUPT) == 0);
	CHECK(load_changed(good, "encryption = off\n", "encryption = maybe\n", RR_ERR_CORRUPT) == 0);
	CHECK(load_changed(good, "partitions = 3\n", "partitions = 0\n", RR_ERR_CORRUPT) == 0);
	CHECK(rr_file_unlink(path) == RR_OK);
	CHECK(bench_manifest_load(FIXTURE, &m) == RR_ERR_NOT_FOUND);

	bench_apply_t a = {.fixture = FIXTURE, .dir = WORK};
	bench_report_t r;

	CHECK(bench_apply_run(&a, &r) == RR_ERR_NOT_FOUND);
	rm_dir(FIXTURE);
	return 0;
}

int main(void)
{
	rr_log_set_level(RR_LOG_ERROR);
	CHECK(test_commit() == 0);
	CHECK(test_commit_interval() == 0);
	CHECK(test_apply(false) == 0);
	CHECK(test_apply(true) == 0);
	CHECK(test_apply_rolls(false) == 0);
	CHECK(test_apply_rolls(true) == 0);
	CHECK(test_manifest() == 0);
	return 0;
}
