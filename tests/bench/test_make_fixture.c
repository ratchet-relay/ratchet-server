/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/server/server.h"
#include "ratchet/storage/segment_files.h"
#include "ratchet/storage/topic_reader.h"
#include "rr_bench.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR "test_make_fixture.d"
#define TOPIC_DIR DIR "/topics/1/" BENCH_FIXTURE_TOPIC
#define MESSAGE_BYTES 10001u /* not a multiple of 8 */
#define SEED 77u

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
	char base[] = DIR;

	if (rr_dir_list(DIR, rm_visit, base) == RR_OK) {
		rr_dir_remove(DIR);
	}
}

static int test_data(void)
{
	uint8_t a[16];
	uint8_t b[16];

	bench_data_id(1, 5, a);
	bench_data_id(1, 5, b);
	CHECK(memcmp(a, b, sizeof(a)) == 0);
	bench_data_id(1, 6, b);
	CHECK(memcmp(a, b, sizeof(a)) != 0);
	bench_data_id(2, 5, b);
	CHECK(memcmp(a, b, sizeof(a)) != 0);
	return 0;
}

static int test_check(void)
{
	bench_fixture_t f;

	bench_fixture_defaults(&f);
	CHECK(bench_fixture_check(&f) == RR_OK);
	f.partitions = 65;
	CHECK(bench_fixture_check(&f) == RR_ERR_INVALID);
	bench_fixture_defaults(&f);
	f.segment_bytes = 1024;
	CHECK(bench_fixture_check(&f) == RR_ERR_INVALID);
	bench_fixture_defaults(&f);
	f.message_bytes = (8u << 20) + 1u;
	CHECK(bench_fixture_check(&f) == RR_ERR_INVALID);
	bench_fixture_defaults(&f);
	f.data_bytes = 10;
	CHECK(bench_fixture_check(&f) == RR_ERR_INVALID);
	bench_fixture_defaults(&f);
	f.batch = 0;
	CHECK(bench_fixture_check(&f) == RR_ERR_INVALID);
	return 0;
}

static int read_all(const bench_fixture_t *f, const uint8_t *kek)
{
	static uint8_t want[MESSAGE_BYTES];
	uint8_t id[RR_IDEM_KEY_BYTES];
	uint64_t total = bench_fixture_messages(f);
	rr_topic_reader_t *r = NULL;
	rr_topic_msg_t m;
	bool got = false;

	CHECK(rr_topic_reader_open(TOPIC_DIR, f->partitions, kek, 1, &r) == RR_OK);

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

static int test_build(bool encryption)
{
	static rr_config_t cfg;
	bench_fixture_t f;
	uint8_t kek[RR_KEY_BYTES];
	uint64_t *bases = NULL;
	size_t files = 0;
	rr_server_t *srv = NULL;
	uint32_t topic_id = 0;
	rr_path_kind_t kind;

	clean();
	bench_fixture_defaults(&f);
	f.dir = DIR;
	f.seed = SEED;
	f.data_bytes = 40u << 20;
	f.message_bytes = MESSAGE_BYTES;
	f.segment_bytes = 16u << 20;
	f.partitions = 1;
	f.encryption = encryption;
	CHECK(bench_fixture_build(&f) == RR_OK);
	CHECK(rr_path_kind(DIR "/" BENCH_FIXTURE_MANIFEST, &kind) == RR_OK && kind == RR_PATH_FILE);
	CHECK(rr_segment_list(TOPIC_DIR, 0, &bases, &files) == RR_OK && files == 3);
	rr_free(bases);

	CHECK(bench_fixture_config(DIR, encryption, &cfg) == RR_OK);
	CHECK(!encryption || rr_crypto_load_kek(cfg.global.kek_path, kek) == RR_OK);
	CHECK(read_all(&f, encryption ? kek : NULL) == 0);

	/* A server starts on the fixture and knows the topic. */
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_topic_find(srv, BENCH_FIXTURE_TOPIC, &topic_id) == RR_OK);
	rr_server_destroy(srv);

	CHECK(bench_fixture_build(&f) == RR_ERR_EXISTS);
	clean();
	return 0;
}

/* All 72 MB in one transaction would pass RR_TXN_ENTRY_MAX_BYTES. */
static int test_large_messages(void)
{
	bench_fixture_t f;

	clean();
	bench_fixture_defaults(&f);
	f.dir = DIR;
	f.message_bytes = 8u << 20;
	f.data_bytes = 72u << 20;
	f.encryption = false;
	CHECK(f.batch == 100 && bench_fixture_build(&f) == RR_OK);
	clean();
	return 0;
}

/* One message per transaction: more transactions than the request pool holds are in flight. */
static int test_small_transactions(void)
{
	bench_fixture_t f;
	rr_topic_reader_t *r = NULL;
	rr_topic_msg_t m;
	bool got = true;
	uint64_t count = 0;

	clean();
	bench_fixture_defaults(&f);
	f.dir = DIR;
	f.message_bytes = 16;
	f.data_bytes = 16u * 20000u;
	f.segment_bytes = 16u << 20;
	f.partitions = 1;
	f.batch = 1;
	f.encryption = false;
	CHECK(bench_fixture_build(&f) == RR_OK);
	CHECK(rr_topic_reader_open(TOPIC_DIR, f.partitions, NULL, 1, &r) == RR_OK);

	while (got) {
		CHECK(rr_topic_reader_next(r, UINT64_MAX, &m, &got) == RR_OK);
		CHECK(!got || m.topic_seq == ++count);
	}

	rr_topic_reader_close(r);
	CHECK(count == 20000u);
	clean();
	return 0;
}

int main(void)
{
	rr_log_set_level(RR_LOG_ERROR);
	CHECK(test_data() == 0);
	CHECK(test_check() == 0);
	CHECK(test_build(false) == 0);
	CHECK(test_build(true) == 0);
	CHECK(test_large_messages() == 0);
	CHECK(test_small_transactions() == 0);
	return 0;
}
