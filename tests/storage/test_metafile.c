#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/crc32c.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/metafile.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR "test_metafile.tmp"
#define FILE_PATH DIR "/meta.mta"
#define TMP_PATH DIR "/meta.mta.tmp"
#define GROUP 7u
#define RR_META_FIXED_BYTES_TEST 60u   /* up to the member count when there is no topic */
#define RR_META_CRC_BYTES_TEST 4u      /* the CRC32C at the end of the file */
#define RR_META_SETTING_BYTES_TEST 10u /* one saved setting: key (2), value (8) */
#define RR_META_CERTS_HEAD_TEST 12u    /* certificate table version (8), row count (4) */

static void clean(void)
{
	rr_file_unlink(FILE_PATH);
	rr_file_unlink(TMP_PATH);
	rr_dir_remove(DIR);
}

static int fill(rr_meta_t *m)
{
	const uint64_t a[3] = {10, 0, 5};
	const uint64_t b[1] = {99};

	m->term = 4;
	m->voted_for = 2;
	m->applied_index = 123;
	m->last_commit_time = 1700000000123456u;
	CHECK(rr_meta_set_topic(m, 1, 11, 3, a) == RR_OK);
	CHECK(rr_meta_set_topic(m, 2, 100, 1, b) == RR_OK);

	/* Topic 1 has a saved config, topic 2 has none. */
	rr_topic_def_t def = {.topic_id = 1,
	                      .group_id = 1,
	                      .partition_count = 3,
	                      .encrypted = 1,
	                      .max_message_bytes = 1u << 20,
	                      .segment_bytes = 1ull << 30};

	snprintf(def.name, sizeof(def.name), "orders");
	CHECK(rr_meta_set_topic_def(m, &def) == RR_OK);

	m->member_count = 3;
	m->members_index = 0x1122334455667788u;
	m->members[0].id = 1;
	m->members[0].voting = 1;
	m->members[1].id = 2;
	m->members[1].voting = 1;
	m->members[1].port = 7443;
	snprintf(m->members[1].host, sizeof(m->members[1].host), "node2.example.org");
	m->members[2].id = 5;
	m->members[2].read_only = 1;
	m->members[2].port = 9;
	snprintf(m->members[2].host, sizeof(m->members[2].host), "10.0.0.5");
	return 0;
}

static int same(const rr_meta_t *x, const rr_meta_t *y)
{
	CHECK(x->group_id == y->group_id && x->term == y->term && x->voted_for == y->voted_for);
	CHECK(x->applied_index == y->applied_index && x->last_commit_time == y->last_commit_time);
	CHECK(x->topic_count == y->topic_count && x->member_count == y->member_count);
	CHECK(x->members_index == y->members_index);

	for (size_t i = 0; i < x->member_count; i++) {
		CHECK(x->members[i].id == y->members[i].id && x->members[i].voting == y->members[i].voting);
		CHECK(x->members[i].read_only == y->members[i].read_only);
		CHECK(x->members[i].port == y->members[i].port);
		CHECK(strcmp(x->members[i].host, y->members[i].host) == 0);
	}

	for (size_t i = 0; i < x->topic_count; i++) {
		const rr_meta_topic_t *a = &x->topics[i];
		const rr_meta_topic_t *b = rr_meta_find_topic(y, a->topic_id);

		CHECK(b != NULL && a->partition_count == b->partition_count);
		CHECK(a->next_seq == b->next_seq);
		CHECK(strcmp(a->name, b->name) == 0 && a->encrypted == b->encrypted);
		CHECK(a->max_message_bytes == b->max_message_bytes && a->segment_bytes == b->segment_bytes);
		CHECK(memcmp(a->next_offsets, b->next_offsets, a->partition_count * sizeof(uint64_t)) == 0);
		CHECK(memcmp(a->active_bytes, b->active_bytes, a->partition_count * sizeof(uint64_t)) == 0);
	}

	return 0;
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

static int test_roundtrip(void)
{
	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);

	rr_meta_t m;
	rr_meta_t in;

	rr_meta_init(&m, GROUP);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_NOT_FOUND);
	CHECK(in.group_id == GROUP && in.applied_index == 0 && in.topic_count == 0);
	rr_meta_free(&in);

	CHECK(fill(&m) == 0);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK);
	CHECK(same(&m, &in) == 0);
	rr_meta_free(&in);

	const uint64_t c[2] = {7, 8};

	m.applied_index = 200;
	CHECK(rr_meta_set_topic(&m, 1, 50, 2, c) == RR_OK);
	CHECK(m.topic_count == 2);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK);
	CHECK(same(&m, &in) == 0);
	CHECK(rr_meta_find_topic(&in, 1)->partition_count == 2);
	CHECK(rr_meta_find_topic(&in, 3) == NULL);
	rr_meta_free(&in);

	CHECK(rr_meta_load(DIR, GROUP + 1, &in) == RR_ERR_CORRUPT);
	CHECK(in.topic_count == 0);

	rr_meta_free(&m);
	clean();
	return 0;
}

static int test_invalid(void)
{
	rr_meta_t m;
	const uint64_t a[1] = {0};

	rr_meta_init(&m, GROUP);
	CHECK(rr_meta_set_topic(&m, 1, 0, 1, a) == RR_ERR_INVALID);
	CHECK(rr_meta_set_topic(&m, 1, 1, 0, a) == RR_ERR_INVALID);
	CHECK(rr_meta_set_topic(&m, 1, 1, 1, NULL) == RR_ERR_INVALID);
	CHECK(m.topic_count == 0);
	CHECK(rr_meta_save("no_such_dir.tmp", &m) != RR_OK);
	rr_meta_free(&m);
	return 0;
}

static int test_stale_tmp(void)
{
	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);

	rr_meta_t m;
	rr_meta_t in;

	rr_meta_init(&m, GROUP);
	CHECK(fill(&m) == 0);
	CHECK(write_all(TMP_PATH, (const uint8_t *) "junk", 4) == 0);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_NOT_FOUND);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);

	rr_file_t f;

	CHECK(rr_file_open(TMP_PATH, RR_FILE_READ, &f) == RR_ERR_NOT_FOUND);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK);
	CHECK(same(&m, &in) == 0);
	rr_meta_free(&in);
	rr_meta_free(&m);
	clean();
	return 0;
}

/* A torn write or a flipped bit anywhere must fail the load, never return wrong values. */
static int test_damage(void)
{
	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);

	rr_meta_t m;
	rr_meta_t in;
	uint8_t buf[1024];
	size_t len = 0;

	rr_meta_init(&m, GROUP);
	CHECK(fill(&m) == 0);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(read_all(FILE_PATH, buf, sizeof(buf), &len) == 0);
	CHECK(len > RR_META_FIXED_BYTES_TEST && len < sizeof(buf));

	for (size_t cut = 0; cut < len; cut++) {
		CHECK(write_all(FILE_PATH, buf, cut) == 0);

		rr_status_t st = rr_meta_load(DIR, GROUP, &in);

		CHECK(st == RR_ERR_CORRUPT && in.topic_count == 0);
	}

	for (size_t i = 0; i < len; i++) {
		buf[i] ^= 0x10u;
		CHECK(write_all(FILE_PATH, buf, len) == 0);
		CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_CORRUPT);
		buf[i] ^= 0x10u;
	}

	CHECK(write_all(FILE_PATH, buf, len) == 0);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK);
	CHECK(same(&m, &in) == 0);
	rr_meta_free(&in);
	rr_meta_free(&m);
	clean();
	return 0;
}

/* The byte length of the open file of each partition is saved, and a bad one is damage. */
static int test_active_bytes(void)
{
	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);

	rr_meta_t m;
	rr_meta_t in;
	const uint64_t offsets[2] = {7, 8};
	const uint64_t good[2] = {5000001u, 0};
	const uint64_t small[2] = {5000001u, 100};
	const uint64_t zeros[2] = {0, 0};
	uint8_t buf[1024];
	size_t len = 0;

	rr_meta_init(&m, GROUP);
	CHECK(rr_meta_set_topic(&m, 1, 10, 2, offsets) == RR_OK);
	CHECK(memcmp(m.topics[0].active_bytes, zeros, sizeof(zeros)) == 0);
	CHECK(rr_meta_set_topic_active_bytes(&m, 9, good, 2) == RR_ERR_NOT_FOUND);
	CHECK(rr_meta_set_topic_active_bytes(&m, 1, good, 1) == RR_ERR_INVALID);
	CHECK(rr_meta_set_topic_active_bytes(&m, 1, NULL, 2) == RR_ERR_INVALID);
	CHECK(rr_meta_set_topic_active_bytes(&m, 1, small, 2) == RR_ERR_INVALID);
	CHECK(memcmp(m.topics[0].active_bytes, zeros, sizeof(zeros)) == 0);
	CHECK(rr_meta_set_topic_active_bytes(&m, 1, good, 2) == RR_OK);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK);
	CHECK(in.topics[0].active_bytes[0] == 5000001u && in.topics[0].active_bytes[1] == 0);
	CHECK(same(&m, &in) == 0);
	rr_meta_free(&in);

	/* A save refuses a value that a load would refuse. */
	m.topics[0].active_bytes[1] = 100;
	CHECK(rr_meta_save(DIR, &m) == RR_ERR_INVALID);
	m.topics[0].active_bytes[1] = 128;
	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(read_all(FILE_PATH, buf, sizeof(buf), &len) == 0);

	uint8_t key[8];
	size_t at = 0;

	rr_put_le64(key, 5000001u);

	while (at + 8 <= len && memcmp(buf + at, key, 8) != 0) {
		at++;
	}

	CHECK(at + 16 + RR_META_CRC_BYTES_TEST <= len);

	/* The second value, with a good CRC: below the header size is damage, 0 and 128 are not. */
	rr_put_le64(buf + at + 8, 100);
	rr_put_le32(buf + len - RR_META_CRC_BYTES_TEST, rr_crc32c(buf, len - RR_META_CRC_BYTES_TEST));
	CHECK(write_all(FILE_PATH, buf, len) == 0);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_CORRUPT && in.topic_count == 0);
	rr_put_le64(buf + at + 8, 0);
	rr_put_le32(buf + len - RR_META_CRC_BYTES_TEST, rr_crc32c(buf, len - RR_META_CRC_BYTES_TEST));
	CHECK(write_all(FILE_PATH, buf, len) == 0);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK && in.topics[0].active_bytes[1] == 0);
	rr_meta_free(&in);

	/* Setting the offsets again clears the lengths: they belong to one checkpoint. */
	CHECK(rr_meta_set_topic(&m, 1, 11, 2, offsets) == RR_OK);
	CHECK(memcmp(m.topics[0].active_bytes, zeros, sizeof(zeros)) == 0);

	rr_meta_free(&m);
	clean();
	return 0;
}

/* The topic id mark survives a save and load, also above every id, and never lies below one. */
static int test_topic_id_mark(void)
{
	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);

	rr_meta_t m;
	rr_meta_t in;
	uint8_t buf[1024];
	size_t len = 0;

	rr_meta_init(&m, GROUP);
	CHECK(fill(&m) == 0);
	CHECK(m.topic_id_hwm == 2);
	m.topic_id_hwm = 40;
	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK && in.topic_id_hwm == 40);
	rr_meta_free(&in);

	/* A mark below a topic id is refused on save. */
	m.topic_id_hwm = 1;
	CHECK(rr_meta_save(DIR, &m) == RR_ERR_INVALID);
	m.topic_id_hwm = 40;
	CHECK(rr_meta_save(DIR, &m) == RR_OK);

	/* A file with such a mark, and a good CRC, is refused on load. */
	CHECK(read_all(FILE_PATH, buf, sizeof(buf), &len) == 0);
	rr_put_le32(buf + 48, 1);
	rr_put_le32(buf + len - RR_META_CRC_BYTES_TEST, rr_crc32c(buf, len - RR_META_CRC_BYTES_TEST));
	CHECK(write_all(FILE_PATH, buf, len) == 0);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_CORRUPT);

	rr_meta_free(&m);
	clean();
	return 0;
}

static int test_topic_def(void)
{
	rr_meta_t m;
	rr_topic_def_t def;
	const uint64_t a[2] = {0, 0};

	rr_meta_init(&m, GROUP);
	CHECK(rr_meta_set_topic(&m, 5, 1, 2, a) == RR_OK);
	CHECK(rr_meta_topic_def(rr_meta_find_topic(&m, 5), &def) == false);

	memset(&def, 0, sizeof(def));
	def.topic_id = 5;
	def.partition_count = 2;
	def.group_id = 1;
	def.max_message_bytes = 1024;
	def.segment_bytes = 4096;
	snprintf(def.name, sizeof(def.name), "t");
	CHECK(rr_meta_set_topic_def(&m, &def) == RR_OK);

	rr_topic_def_t got;

	CHECK(rr_meta_topic_def(rr_meta_find_topic(&m, 5), &got) == true);
	CHECK(got.topic_id == 5 && got.partition_count == 2 && strcmp(got.name, "t") == 0);

	def.topic_id = 6;
	CHECK(rr_meta_set_topic_def(&m, &def) == RR_ERR_NOT_FOUND);
	def.topic_id = 5;
	def.partition_count = 3;
	CHECK(rr_meta_set_topic_def(&m, &def) == RR_ERR_INVALID);
	def.partition_count = 2;
	snprintf(def.name, sizeof(def.name), "a/b");
	CHECK(rr_meta_set_topic_def(&m, &def) == RR_ERR_INVALID);

	/* A name with no end cannot be saved. */
	memset(m.topics[0].name, 'a', sizeof(m.topics[0].name));
	CHECK(rr_meta_save(DIR, &m) == RR_ERR_INVALID);
	rr_meta_free(&m);
	return 0;
}

static int test_member_limits(void)
{
	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);

	rr_meta_t m;

	rr_meta_init(&m, GROUP);
	m.member_count = 1;
	m.members[0].id = 0;
	CHECK(rr_meta_save(DIR, &m) == RR_ERR_INVALID);
	m.members[0].id = 3;
	memset(m.members[0].host, 'a', sizeof(m.members[0].host));
	CHECK(rr_meta_save(DIR, &m) == RR_ERR_INVALID);
	m.member_count = RR_META_MEMBERS_MAX + 1;
	CHECK(rr_meta_save(DIR, &m) == RR_ERR_INVALID);

	/* A member cannot vote and be read-only at once. */
	m.member_count = 1;
	memset(m.members[0].host, 0, sizeof(m.members[0].host));
	m.members[0].voting = 1;
	m.members[0].read_only = 1;
	CHECK(rr_meta_save(DIR, &m) == RR_ERR_INVALID);
	m.members[0].voting = 0;
	CHECK(rr_meta_save(DIR, &m) == RR_OK);

	/* The flags byte of the first member, with a good CRC: both bits, or an unknown bit, is damage.
	 */
	rr_meta_t in;
	uint8_t buf[256];
	size_t len = 0;
	const size_t flags_at = RR_META_FIXED_BYTES_TEST + 4u + 4u;

	CHECK(read_all(FILE_PATH, buf, sizeof(buf), &len) == 0 && buf[flags_at] == 2);

	const uint8_t bad[] = {3, 4, 6};

	for (size_t i = 0; i < sizeof(bad); i++) {
		buf[flags_at] = bad[i];
		rr_put_le32(buf + len - RR_META_CRC_BYTES_TEST,
		            rr_crc32c(buf, len - RR_META_CRC_BYTES_TEST));
		CHECK(write_all(FILE_PATH, buf, len) == 0);
		CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_CORRUPT);
	}

	buf[flags_at] = 1;
	rr_put_le32(buf + len - RR_META_CRC_BYTES_TEST, rr_crc32c(buf, len - RR_META_CRC_BYTES_TEST));
	CHECK(write_all(FILE_PATH, buf, len) == 0);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK && in.members[0].voting == 1 &&
	      in.members[0].read_only == 0);
	rr_meta_free(&in);
	rr_meta_free(&m);
	clean();
	return 0;
}

static int test_member_host_max(void)
{
	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);

	rr_meta_t m;
	rr_meta_t in;
	static uint8_t buf[1024];
	size_t len = 0;
	const size_t host_len_at = RR_META_FIXED_BYTES_TEST + 4u + 4u + 1u;

	rr_meta_init(&m, GROUP);
	m.member_count = 1;
	m.members[0].id = 3;
	m.members[0].port = 7443;
	memset(m.members[0].host, 'a', RR_NODE_HOST_MAX);
	m.members[0].host[RR_NODE_HOST_MAX] = '\0';
	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK &&
	      strcmp(in.members[0].host, m.members[0].host) == 0);
	rr_meta_free(&in);

	/* One host byte more, with a good CRC, is damage. */
	CHECK(read_all(FILE_PATH, buf, sizeof(buf) - 1u, &len) == 0 &&
	      buf[host_len_at] == RR_NODE_HOST_MAX);

	const size_t host_end = host_len_at + 3u + RR_NODE_HOST_MAX;

	memmove(buf + host_end + 1u, buf + host_end, len - host_end);
	buf[host_end] = 'a';
	buf[host_len_at] = RR_NODE_HOST_MAX + 1u;
	len++;
	rr_put_le32(buf + len - RR_META_CRC_BYTES_TEST, rr_crc32c(buf, len - RR_META_CRC_BYTES_TEST));
	CHECK(write_all(FILE_PATH, buf, len) == 0);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_CORRUPT);
	rr_meta_free(&m);
	clean();
	return 0;
}

static int test_settings(void)
{
	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);

	rr_meta_t m;
	rr_meta_t in;
	uint8_t buf[256];
	size_t len = 0;

	rr_meta_init(&m, GROUP);
	m.setting_count = 2;
	m.settings[0].key = 1;
	m.settings[0].value = 262144;
	m.settings[1].key = 3;
	m.settings[1].value = 3;
	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK && in.setting_count == 2);
	CHECK(in.settings[0].key == 1 && in.settings[0].value == 262144);
	CHECK(in.settings[1].key == 3 && in.settings[1].value == 3);
	rr_meta_free(&in);

	/* The save refuses a key of 0, a key twice and too many settings. */
	m.settings[1].key = 0;
	CHECK(rr_meta_save(DIR, &m) == RR_ERR_INVALID);
	m.settings[1].key = 1;
	CHECK(rr_meta_save(DIR, &m) == RR_ERR_INVALID);
	m.settings[1].key = 3;
	m.setting_count = RR_META_SETTINGS_MAX + 1;
	CHECK(rr_meta_save(DIR, &m) == RR_ERR_INVALID);
	m.setting_count = 2;
	CHECK(rr_meta_save(DIR, &m) == RR_OK);

	/* The load refuses the same damage with a good CRC. No member rows: the count is at 64. */
	const size_t count_at = RR_META_FIXED_BYTES_TEST + 4u;
	const size_t key1_at = count_at + 4u + RR_META_SETTING_BYTES_TEST;

	CHECK(read_all(FILE_PATH, buf, sizeof(buf), &len) == 0 && rr_get_le32(buf + count_at) == 2);

	const size_t at[3] = {count_at, key1_at, count_at + 4u};
	const uint32_t bad[3] = {RR_META_SETTINGS_MAX + 1u, 1u, 0u};

	for (size_t i = 0; i < 3; i++) {
		uint8_t copy[256];

		memcpy(copy, buf, len);

		if (i == 0) {
			rr_put_le32(copy + at[i], bad[i]);
		} else {
			rr_put_le16(copy + at[i], (uint16_t) bad[i]);
		}

		rr_put_le32(copy + len - RR_META_CRC_BYTES_TEST,
		            rr_crc32c(copy, len - RR_META_CRC_BYTES_TEST));
		CHECK(write_all(FILE_PATH, copy, len) == 0);
		CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_CORRUPT);
	}

	rr_meta_free(&m);
	clean();
	return 0;
}

static int test_prepared(void)
{
	rr_meta_t m;
	rr_meta_t in;
	rr_meta_prepared_t prep[2];
	rr_meta_decided_t dec[3];
	uint8_t buf[2048];
	size_t len = 0;

	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);
	rr_meta_init(&m, GROUP);
	CHECK(fill(&m) == 0);

	memset(prep, 0, sizeof(prep));
	prep[0] = (rr_meta_prepared_t) {.index = 40,
	                                .producer_id = 5,
	                                .txn_seq = 6,
	                                .prepare_ts_us = 7,
	                                .payload_len = 800,
	                                .msg_count = 3};
	memset(prep[0].owner, 0xa5, sizeof(prep[0].owner));
	prep[0].owner[31] = 0x01;
	prep[1] = (rr_meta_prepared_t) {.index = 50,
	                                .producer_id = 8,
	                                .txn_seq = 9,
	                                .prepare_ts_us = 10,
	                                .payload_len = 1,
	                                .msg_count = 1};
	prep[1].owner[0] = 'x';
	dec[0] = (rr_meta_decided_t) {.index = 10, .decided_ts_us = 100, .outcome = 1};
	dec[1] = (rr_meta_decided_t) {.index = 20,
	                              .decided_ts_us = 200,
	                              .outcome = 2,
	                              .owner = {1, 2, 3, 4, 5, 6, 7, 8, [31] = 9}};
	dec[2] = (rr_meta_decided_t) {.index = 30, .decided_ts_us = 300, .outcome = 1};
	CHECK(rr_meta_set_prepared(&m, prep, 2) == RR_OK);
	CHECK(rr_meta_set_decided(&m, dec, 3) == RR_OK);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);

	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK);
	CHECK(in.prepared_count == 2 && in.decided_count == 3);
	CHECK(in.prepared[0].index == 40 && in.prepared[0].producer_id == 5 &&
	      in.prepared[0].txn_seq == 6 && in.prepared[0].prepare_ts_us == 7);
	CHECK(in.prepared[0].payload_len == 800 && in.prepared[0].msg_count == 3);
	CHECK(memcmp(in.prepared[0].owner, prep[0].owner, RR_PRINCIPAL_HASH_BYTES) == 0);
	CHECK(in.prepared[1].index == 50 && in.prepared[1].owner[0] == 'x');
	CHECK(in.decided[1].index == 20 && in.decided[1].decided_ts_us == 200 &&
	      in.decided[1].outcome == 2);
	CHECK(in.decided[1].owner[0] == 1 && in.decided[1].owner[7] == 8 &&
	      in.decided[1].owner[31] == 9);
	CHECK(in.decided[0].owner[0] == 0 && in.decided[2].owner[7] == 0);
	rr_meta_free(&in);

	/* A cut or a flipped bit fails the load. */
	CHECK(read_all(FILE_PATH, buf, sizeof(buf), &len) == 0);

	for (size_t cut = 0; cut < len; cut += 7) {
		CHECK(write_all(FILE_PATH, buf, cut) == 0);
		CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_CORRUPT);
	}

	/* Bad tables are refused when set. */
	prep[1].index = 40;
	CHECK(rr_meta_set_prepared(&m, prep, 2) == RR_ERR_INVALID);
	prep[1].index = 50;
	memset(prep[1].owner, 0, sizeof(prep[1].owner));
	CHECK(rr_meta_set_prepared(&m, prep, 2) == RR_ERR_INVALID);
	dec[1].outcome = 3;
	CHECK(rr_meta_set_decided(&m, dec, 3) == RR_ERR_INVALID);
	CHECK(m.prepared_count == 2 && m.decided_count == 3);

	/* No tables saves and loads as empty. */
	CHECK(rr_meta_set_prepared(&m, NULL, 0) == RR_OK && rr_meta_set_decided(&m, NULL, 0) == RR_OK);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK && in.prepared_count == 0 &&
	      in.decided_count == 0);
	rr_meta_free(&in);
	rr_meta_free(&m);
	clean();
	return 0;
}

static int test_local_cursors(void)
{
	rr_meta_t m;
	rr_meta_t in;
	rr_meta_cursor_t rep[1];
	rr_meta_cursor_t loc[2];
	uint8_t buf[2048];
	size_t len = 0;

	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);
	rr_meta_init(&m, GROUP);
	CHECK(fill(&m) == 0);

	memset(rep, 0, sizeof(rep));
	memset(loc, 0, sizeof(loc));
	rep[0] = (rr_meta_cursor_t) {.topic_id = 1, .generation = 2, .value = 30};
	snprintf(rep[0].name, sizeof(rep[0].name), "a");
	loc[0] = (rr_meta_cursor_t) {.topic_id = 1, .generation = 2, .value = 35};
	snprintf(loc[0].name, sizeof(loc[0].name), "a");
	loc[1] = (rr_meta_cursor_t) {.topic_id = 2, .generation = 0, .value = 9};
	snprintf(loc[1].name, sizeof(loc[1].name), "b");
	CHECK(rr_meta_set_cursors(&m, rep, 1) == RR_OK);
	CHECK(rr_meta_set_local_cursors(&m, loc, 2) == RR_OK);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);

	/* Both tables come back and stay apart. */
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK);
	CHECK(in.cursor_count == 1 && in.cursors[0].value == 30);
	CHECK(in.local_cursor_count == 2 && in.local_cursors[0].value == 35 &&
	      in.local_cursors[0].generation == 2 && strcmp(in.local_cursors[1].name, "b") == 0 &&
	      in.local_cursors[1].topic_id == 2 && in.local_cursors[1].value == 9);
	rr_meta_free(&in);

	/* A cut file fails the load. */
	CHECK(read_all(FILE_PATH, buf, sizeof(buf), &len) == 0);

	for (size_t cut = 0; cut < len; cut += 5) {
		CHECK(write_all(FILE_PATH, buf, cut) == 0);
		CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_CORRUPT);
	}

	/* Rows out of order, a zero topic id or too many rows are refused. */
	CHECK(rr_meta_set_local_cursors(&m, loc, 2) == RR_OK);
	loc[1].topic_id = 1;
	snprintf(loc[1].name, sizeof(loc[1].name), "0");
	CHECK(rr_meta_set_local_cursors(&m, loc, 2) == RR_ERR_INVALID);
	loc[1].topic_id = 0;
	CHECK(rr_meta_set_local_cursors(&m, loc, 2) == RR_ERR_INVALID);
	CHECK(rr_meta_set_local_cursors(&m, NULL, 1) == RR_ERR_INVALID);
	CHECK(m.local_cursor_count == 2);

	/* No local cursors saves and loads as empty. */
	CHECK(rr_meta_set_local_cursors(&m, NULL, 0) == RR_OK);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK && in.local_cursor_count == 0 &&
	      in.cursor_count == 1);
	rr_meta_free(&in);
	rr_meta_free(&m);
	clean();
	return 0;
}

/* A file with leases survives only whole. */
static int test_leases(void)
{
	rr_meta_t m;
	rr_meta_t in;
	rr_meta_lease_t rows[2];
	uint8_t buf[2048];
	size_t len = 0;

	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);
	rr_meta_init(&m, GROUP);
	CHECK(fill(&m) == 0);

	memset(rows, 0, sizeof(rows));
	rows[0] = (rr_meta_lease_t) {.topic_id = 1, .owner_node = 2, .owner_session = 40};
	snprintf(rows[0].name, sizeof(rows[0].name), "audit");
	rows[1] = (rr_meta_lease_t) {.topic_id = 2, .owner_node = 3, .owner_session = 41};
	snprintf(rows[1].name, sizeof(rows[1].name), "billing");
	CHECK(rr_meta_set_leases(&m, rows, 2) == RR_OK);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);

	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK);
	CHECK(in.lease_count == 2 && in.leases[0].owner_node == 2 && in.leases[0].owner_session == 40);
	CHECK(strcmp(in.leases[1].name, "billing") == 0 && in.leases[1].topic_id == 2);
	CHECK(in.leases[1].owner_node == 3 && in.leases[1].owner_session == 41);
	rr_meta_free(&in);

	/* Every cut and every flipped byte fails the load. */
	CHECK(read_all(FILE_PATH, buf, sizeof(buf), &len) == 0);

	for (size_t cut = 0; cut < len; cut++) {
		CHECK(write_all(FILE_PATH, buf, cut) == 0);
		CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_CORRUPT);
	}

	for (size_t i = 0; i < len; i++) {
		buf[i] ^= 0x10u;
		CHECK(write_all(FILE_PATH, buf, len) == 0);
		CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_CORRUPT);
		buf[i] ^= 0x10u;
	}

	/* Rows out of order, a zero owner or too many rows are refused. */
	CHECK(rr_meta_set_leases(&m, rows, 2) == RR_OK);
	rows[1].topic_id = 1;
	snprintf(rows[1].name, sizeof(rows[1].name), "0");
	CHECK(rr_meta_set_leases(&m, rows, 2) == RR_ERR_INVALID);
	rows[1] = (rr_meta_lease_t) {.topic_id = 2, .owner_node = 0, .owner_session = 41};
	snprintf(rows[1].name, sizeof(rows[1].name), "b");
	CHECK(rr_meta_set_leases(&m, rows, 2) == RR_ERR_INVALID);
	CHECK(rr_meta_set_leases(&m, NULL, 1) == RR_ERR_INVALID);
	CHECK(m.lease_count == 2);

	rr_meta_free(&m);
	clean();
	return 0;
}

/* The first sequence and the retention of each topic survive a save and a load. */
static int test_retention(void)
{
	rr_meta_t m;
	rr_meta_t in;
	uint8_t buf[2048];
	size_t len = 0;

	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);
	rr_meta_init(&m, GROUP);
	CHECK(fill(&m) == 0);
	CHECK(m.topic_count >= 2);

	/* A new topic starts with the first sequence 1 and no retention. */
	CHECK(m.topics[0].first_seq == 1 && m.topics[0].retention_ms == 0);
	CHECK(rr_meta_set_topic_first_seq(&m, m.topics[1].topic_id, 0) == RR_ERR_INVALID);
	CHECK(rr_meta_set_topic_first_seq(&m, 999, 5) == RR_ERR_NOT_FOUND);
	CHECK(rr_meta_set_topic_first_seq(&m, m.topics[1].topic_id, 3) == RR_OK);

	rr_topic_def_t def = {0};

	def.topic_id = m.topics[1].topic_id;
	def.partition_count = m.topics[1].partition_count;
	def.group_id = 1;
	def.max_message_bytes = 1024;
	def.segment_bytes = 4096;
	def.retention_ms = 86400000ull;
	def.settings_version = 4;
	snprintf(def.name, sizeof(def.name), "audit");
	CHECK(rr_meta_set_topic_def(&m, &def) == RR_OK);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);

	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK);
	CHECK(in.topics[0].first_seq == 1 && in.topics[0].retention_ms == 0);
	CHECK(in.topics[1].first_seq == 3 && in.topics[1].retention_ms == 86400000ull);
	CHECK(in.topics[1].settings_version == 4 && in.topics[0].settings_version == 0);
	CHECK(same(&m, &in) == 0);
	rr_meta_free(&in);

	/* Every cut and every flipped byte fails the load. */
	CHECK(read_all(FILE_PATH, buf, sizeof(buf), &len) == 0);

	for (size_t cut = 0; cut < len; cut++) {
		CHECK(write_all(FILE_PATH, buf, cut) == 0);
		CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_CORRUPT);
	}

	for (size_t i = 0; i < len; i++) {
		buf[i] ^= 0x10u;
		CHECK(write_all(FILE_PATH, buf, len) == 0);
		CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_CORRUPT);
		buf[i] ^= 0x10u;
	}

	/* A first sequence past the next sequence is damage, even with a good CRC. */
	CHECK(write_all(FILE_PATH, buf, len) == 0);
	rr_put_le64(buf + len - RR_META_CRC_BYTES_TEST - RR_META_CERTS_HEAD_TEST - 1u - 16u -
	                24u * (size_t) m.topic_count,
	            1ull << 60);
	rr_put_le32(buf + len - RR_META_CRC_BYTES_TEST, rr_crc32c(buf, len - RR_META_CRC_BYTES_TEST));
	CHECK(write_all(FILE_PATH, buf, len) == 0);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_CORRUPT);

	rr_meta_free(&m);
	clean();
	return 0;
}

/* The enabled extensions and their version survive a save and a load. */
static int test_topic_exts(void)
{
	rr_meta_t m;
	rr_meta_t back;
	rr_topic_def_t def;
	rr_topic_def_t got;
	const uint64_t a[1] = {0};

	CHECK(rr_dir_create(DIR) == RR_OK);
	rr_meta_init(&m, GROUP);
	CHECK(rr_meta_set_topic(&m, 1, 1, 1, a) == RR_OK);
	CHECK(rr_meta_set_topic(&m, 2, 1, 1, a) == RR_OK);

	memset(&def, 0, sizeof(def));
	def.topic_id = 1;
	def.partition_count = 1;
	def.group_id = 1;
	def.max_message_bytes = 1024;
	def.segment_bytes = 4096;
	def.settings_version = 1;
	def.ext_version = 5;
	def.ext_count = 2;
	snprintf(def.exts[0].name, sizeof(def.exts[0].name), "rr_protobuf");
	def.exts[0].flags = RR_TOPIC_EXT_APPLY_HOOKS;
	snprintf(def.exts[1].name, sizeof(def.exts[1].name), "stats");
	snprintf(def.name, sizeof(def.name), "orders");
	CHECK(rr_meta_set_topic_def(&m, &def) == RR_OK);

	/* Topic 2 has no extension. */
	def.topic_id = 2;
	def.ext_count = 0;
	def.ext_version = 1;
	memset(def.exts, 0, sizeof(def.exts));
	snprintf(def.name, sizeof(def.name), "audit");
	CHECK(rr_meta_set_topic_def(&m, &def) == RR_OK);
	m.topic_id_hwm = 2;

	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(rr_meta_load(DIR, GROUP, &back) == RR_OK);
	CHECK(rr_meta_topic_def(rr_meta_find_topic(&back, 1), &got));
	CHECK(got.ext_version == 5 && got.ext_count == 2);
	CHECK(strcmp(got.exts[0].name, "rr_protobuf") == 0 && got.exts[0].flags == 1);
	CHECK(strcmp(got.exts[1].name, "stats") == 0 && got.exts[1].flags == 0);
	CHECK(rr_meta_topic_def(rr_meta_find_topic(&back, 2), &got));
	CHECK(got.ext_version == 1 && got.ext_count == 0);
	rr_meta_free(&back);

	/* A repeated name, a bad name and too many names cannot be saved. */
	snprintf(m.topics[0].exts[1].name, sizeof(m.topics[0].exts[1].name), "rr_protobuf");
	CHECK(rr_meta_save(DIR, &m) == RR_ERR_INVALID);
	snprintf(m.topics[0].exts[1].name, sizeof(m.topics[0].exts[1].name), "Bad-Name");
	CHECK(rr_meta_save(DIR, &m) == RR_ERR_INVALID);
	snprintf(m.topics[0].exts[1].name, sizeof(m.topics[0].exts[1].name), "stats");
	m.topics[0].ext_count = RR_TOPIC_EXTS_MAX + 1u;
	CHECK(rr_meta_save(DIR, &m) == RR_ERR_INVALID);
	m.topics[0].ext_count = 2;
	CHECK(rr_meta_save(DIR, &m) == RR_OK);

	rr_meta_free(&m);
	clean();
	return 0;
}

static int test_groups(void)
{
	rr_meta_group_t rows[2] = {{.id = 2, .name = "billing"}, {.id = 5, .name = "audit"}};
	rr_meta_t m;
	rr_meta_t in;

	rows[0].place.flags = RR_GROUP_FLAG_ALL_NODES;
	rows[1].place.flags = RR_GROUP_FLAG_ALL_NODES;
	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);
	rr_meta_init(&m, GROUP);
	CHECK(m.group_id_hwm == 1);
	CHECK(rr_meta_set_groups(&m, 4, rows, 2) == RR_ERR_INVALID);
	CHECK(rr_meta_set_groups(&m, 7, rows, 2) == RR_OK);
	m.join_floor = 99;
	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK);
	CHECK(in.group_count == 2 && in.group_id_hwm == 7 && in.join_floor == 99);
	CHECK(in.groups[0].id == 2 && strcmp(in.groups[0].name, "billing") == 0);
	CHECK(in.groups[1].id == 5 && strcmp(in.groups[1].name, "audit") == 0);
	rr_meta_free(&in);

	rows[1].id = 2;
	CHECK(rr_meta_set_groups(&m, 7, rows, 2) == RR_ERR_INVALID);
	rows[1].id = 5;
	rows[0].id = 1;
	CHECK(rr_meta_set_groups(&m, 7, rows, 2) == RR_ERR_INVALID);
	rr_meta_free(&m);
	clean();
	return 0;
}

/* The largest row: a 255-byte name, 16 members, 5 voters, a 64-byte zone, 8 tags of 32 bytes. */
static void largest_row(rr_meta_group_t *g)
{
	memset(g, 0, sizeof(*g));
	g->id = 9;
	memset(g->name, 'n', RR_TOPIC_NAME_MAX - 1);
	g->changed_index = 0x1122334455667788ull;

	for (uint32_t i = 0; i < RR_GROUP_MEMBERS_MAX; i++) {
		g->place.members.ids[i] = 0x7ffffff0u + i;
	}

	g->place.members.count = RR_GROUP_MEMBERS_MAX;
	g->place.members.voters = 0x1f;
	g->place.preferred_leader = 0x7ffffff1u;
	memset(g->place.zone, 'z', RR_ZONE_MAX);
	g->place.tag_count = RR_TAGS_MAX;

	for (uint8_t i = 0; i < RR_TAGS_MAX; i++) {
		memset(g->place.tags[i], 'a' + i, RR_TAG_MAX);
	}
}

static int same_row(const rr_meta_group_t *a, const rr_meta_group_t *b)
{
	const rr_group_place_t *p = &a->place;
	const rr_group_place_t *q = &b->place;

	return a->id == b->id && strcmp(a->name, b->name) == 0 &&
	       a->changed_index == b->changed_index && p->flags == q->flags &&
	       p->preferred_leader == q->preferred_leader && p->tag_count == q->tag_count &&
	       p->members.count == q->members.count && p->members.voters == q->members.voters &&
	       memcmp(p->members.ids, q->members.ids, sizeof(p->members.ids)) == 0 &&
	       strcmp(p->zone, q->zone) == 0 && memcmp(p->tags, q->tags, sizeof(p->tags)) == 0;
}

static int test_group_rows(void)
{
	rr_meta_group_t row;
	rr_meta_t m;
	rr_meta_t in;
	size_t len_small = 0;
	size_t len = 0;
	static uint8_t buf[4096];

	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);
	rr_meta_init(&m, GROUP);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(read_all(FILE_PATH, buf, sizeof(buf), &len_small) == 0);

	largest_row(&row);
	CHECK(rr_meta_set_groups(&m, 9, &row, 1) == RR_OK);
	CHECK(rr_group_members_put(&m.applied_members, 4, true) == RR_OK);
	CHECK(rr_group_members_put(&m.applied_members, 2, false) == RR_OK);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(read_all(FILE_PATH, buf, sizeof(buf), &len) == 0);
	CHECK(len == len_small + 687u + 2u * 5u);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK);
	CHECK(in.group_count == 1 && same_row(&in.groups[0], &row));
	CHECK(in.applied_members.count == 2 && in.applied_members.ids[0] == 2 &&
	      in.applied_members.ids[1] == 4 && in.applied_members.voters == 2);
	rr_meta_free(&in);

	/* Each placement rule refuses the row, through the setter and on save. */
	largest_row(&row);
	row.place.members.voters = 0x3f;
	CHECK(rr_meta_set_groups(&m, 9, &row, 1) == RR_ERR_INVALID);
	largest_row(&row);
	row.place.members.ids[3] = row.place.members.ids[2];
	CHECK(rr_meta_set_groups(&m, 9, &row, 1) == RR_ERR_INVALID);
	largest_row(&row);
	row.place.flags = 4;
	CHECK(rr_meta_set_groups(&m, 9, &row, 1) == RR_ERR_INVALID);
	largest_row(&row);
	row.place.preferred_leader = 0x7ffffffau;
	CHECK(rr_meta_set_groups(&m, 9, &row, 1) == RR_ERR_INVALID);
	largest_row(&row);
	row.place.tags[3][0] = '/';
	CHECK(rr_meta_set_groups(&m, 9, &row, 1) == RR_ERR_INVALID);
	largest_row(&row);
	memset(&row.place.members, 0, sizeof(row.place.members));
	CHECK(rr_meta_set_groups(&m, 9, &row, 1) == RR_ERR_INVALID);
	row.place.flags = RR_GROUP_FLAG_ALL_NODES;
	row.place.preferred_leader = 0;
	CHECK(rr_meta_set_groups(&m, 9, &row, 1) == RR_OK);
	m.applied_members.ids[1] = 2;
	CHECK(rr_meta_save(DIR, &m) == RR_ERR_INVALID);
	m.applied_members.ids[1] = 4;

	/* Damage on disk, sealed with a good CRC: the load refuses it. */
	largest_row(&row);
	CHECK(rr_meta_set_groups(&m, 9, &row, 1) == RR_OK);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(read_all(FILE_PATH, buf, sizeof(buf), &len) == 0);

	size_t tail = RR_META_CRC_BYTES_TEST + RR_META_CERTS_HEAD_TEST;
	size_t at = len - tail - 11u - 687u;
	size_t member = at + 24u + 255u;
	size_t damage[][2] = {
	    {at + 9, 1},           /* reserved */
	    {at + 5, 2},           /* unknown flag */
	    {at + 6, 17},          /* member count */
	    {at + 7, 65},          /* zone length */
	    {at + 8, 9},           /* tag count */
	    {member + 4, 2},       /* member flag */
	    {member + 5, 0xf0},    /* the second id below the first */
	    {member + 80, '/'},    /* zone byte */
	    {member + 144, 0},     /* tag length */
	    {len - tail - 11, 17}, /* applied member count */
	    {len - tail - 1, 2},   /* applied member flag */
	};

	for (size_t i = 0; i < sizeof(damage) / sizeof(damage[0]); i++) {
		static uint8_t copy[4096];

		memcpy(copy, buf, len);
		copy[damage[i][0]] = (uint8_t) damage[i][1];
		rr_put_le32(copy + len - RR_META_CRC_BYTES_TEST,
		            rr_crc32c(copy, len - RR_META_CRC_BYTES_TEST));
		CHECK(write_all(FILE_PATH, copy, len) == 0);
		CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_CORRUPT);
		rr_meta_free(&in);
	}

	CHECK(write_all(FILE_PATH, buf, len) == 0);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK);
	rr_meta_free(&in);
	rr_meta_free(&m);
	clean();
	return 0;
}

static char names[RR_CERT_ROWS_MAX + 1u][RR_CERT_NAME_MAX];

static rr_cert_row_t cert(uint8_t kind, const char *name, uint8_t fp0)
{
	rr_cert_row_t r;

	memset(&r, 0, sizeof(r));
	r.kind = kind;
	r.name = name;
	r.name_len = (uint16_t) strlen(name);
	r.last_day = 20427;
	r.not_before = -5;
	r.not_after = 1893456000;
	r.fp[0] = fp0;
	r.issuer[31] = 0x42;
	return r;
}

static int same_cert(const rr_cert_row_t *a, const rr_cert_row_t *b)
{
	return a->kind == b->kind && a->flags == b->flags && a->name_len == b->name_len &&
	       memcmp(a->name, b->name, a->name_len) == 0 && a->last_day == b->last_day &&
	       a->not_before == b->not_before && a->not_after == b->not_after &&
	       memcmp(a->fp, b->fp, RR_CERT_FP_BYTES) == 0 &&
	       memcmp(a->issuer, b->issuer, RR_CERT_FP_BYTES) == 0;
}

static int test_certs(void)
{
	rr_cert_row_t rows[6] = {
	    cert(RR_CERT_KIND_LEAF, "spiffe://x/a", 9), cert(RR_CERT_KIND_LEAF, "spiffe://x/a", 10),
	    cert(RR_CERT_KIND_LEAF, "spiffe://x/ab", 1), cert(RR_CERT_KIND_CA, "CN=Issuing, O=X", 7)};
	rr_meta_t m;
	rr_meta_t in;

	rows[3].flags = RR_CERT_FLAG_NAME_CUT;
	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);
	rr_meta_init(&m, GROUP);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK);
	CHECK(in.cert_count == 0 && in.cert_version == 0 && in.certs == NULL);
	rr_meta_free(&in);

	CHECK(rr_meta_set_certs(&m, 77, rows, 4) == RR_OK);
	CHECK(m.certs[0].name != rows[0].name && m.cert_version == 77);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK);
	CHECK(in.cert_count == 4 && in.cert_version == 77);

	for (size_t i = 0; i < 4; i++) {
		CHECK(same_cert(&in.certs[i], &rows[i]));
	}

	rr_meta_free(&in);

	/* Order: by kind, then name (a prefix first), then fingerprint. */
	CHECK(rr_meta_cert_cmp(&rows[0], &rows[1]) < 0 && rr_meta_cert_cmp(&rows[1], &rows[2]) < 0);
	CHECK(rr_meta_cert_cmp(&rows[2], &rows[3]) < 0 && rr_meta_cert_cmp(&rows[1], &rows[1]) == 0);
	CHECK(rr_meta_set_certs(&m, 78, rows + 1, 1) == RR_OK && m.cert_count == 1);

	rr_cert_row_t bad[2] = {rows[1], rows[0]};

	CHECK(rr_meta_set_certs(&m, 79, bad, 2) == RR_ERR_INVALID);
	bad[1] = rows[1];
	CHECK(rr_meta_set_certs(&m, 79, bad, 2) == RR_ERR_INVALID);

	/* One fingerprint under two names. */
	bad[0] = rows[0];
	bad[1] = rows[2];
	bad[1].fp[0] = 9;
	CHECK(rr_meta_set_certs(&m, 79, bad, 2) == RR_ERR_INVALID);
	bad[1].kind = RR_CERT_KIND_CA;
	CHECK(rr_meta_set_certs(&m, 79, bad, 2) == RR_OK);
	bad[1].not_after = bad[1].not_before - 1;
	CHECK(rr_meta_set_certs(&m, 79, bad, 2) == RR_ERR_INVALID);
	CHECK(m.cert_version == 79 && m.cert_count == 2);

	/* Four leaf rows of one principal, not five; five CA rows of one subject are fine. */
	for (uint8_t i = 0; i < 5; i++) {
		rows[i] = cert(RR_CERT_KIND_LEAF, "spiffe://x/a", (uint8_t) (i + 1));
	}

	CHECK(rr_meta_set_certs(&m, 80, rows, 4) == RR_OK);
	CHECK(rr_meta_set_certs(&m, 81, rows, 5) == RR_ERR_INVALID);
	rows[5] = cert(RR_CERT_KIND_LEAF, "spiffe://x/b", 9);
	rows[4] = rows[5];
	CHECK(rr_meta_set_certs(&m, 81, rows, 5) == RR_OK);

	for (uint8_t i = 0; i < 5; i++) {
		rows[i] = cert(RR_CERT_KIND_CA, "CN=A", (uint8_t) (i + 1));
	}

	CHECK(rr_meta_set_certs(&m, 82, rows, 5) == RR_OK);
	CHECK(rr_meta_set_certs(&m, 83, NULL, RR_CERT_ROWS_MAX + 1) == RR_ERR_INVALID);
	CHECK(m.cert_version == 82);
	rr_meta_free(&m);
	clean();
	return 0;
}

/* A file whose certificate rows break a rule, sealed with a good CRC, does not load. */
static int test_cert_damage(void)
{
	rr_cert_row_t rows[2] = {cert(RR_CERT_KIND_LEAF, "spiffe://x/a", 1),
	                         cert(RR_CERT_KIND_LEAF, "spiffe://x/a", 2)};
	static uint8_t buf[4096];
	static uint8_t copy[4096];
	size_t len = 0;
	rr_meta_t m;
	rr_meta_t in;

	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);
	rr_meta_init(&m, GROUP);
	CHECK(rr_meta_set_certs(&m, 5, rows, 2) == RR_OK);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(read_all(FILE_PATH, buf, sizeof(buf), &len) == 0);

	size_t second = len - RR_META_CRC_BYTES_TEST - (RR_CERT_ROW_FIXED + 12u);
	size_t head = second - (RR_CERT_ROW_FIXED + 12u) - RR_META_CERTS_HEAD_TEST;
	size_t damage[][2] = {
	    {head + 8, 3},      /* a row count above the rows */
	    {head + 9, 0x10},   /* a row count above the table bound */
	    {second, 3},        /* kind */
	    {second + 1, 1},    /* a flag on a leaf */
	    {second + 24, 1},   /* the same key as the first row */
	    {second + 24, 0},   /* below the first row */
	    {second + 88, ' '}, /* a name byte */
	    {second + 2, 13},   /* a name longer than the bytes left */
	};

	CHECK(buf[head + 8] == 2 && buf[second + 24] == 2);

	for (size_t i = 0; i < sizeof(damage) / sizeof(damage[0]); i++) {
		memcpy(copy, buf, len);
		copy[damage[i][0]] = (uint8_t) damage[i][1];
		rr_put_le32(copy + len - RR_META_CRC_BYTES_TEST,
		            rr_crc32c(copy, len - RR_META_CRC_BYTES_TEST));
		CHECK(write_all(FILE_PATH, copy, len) == 0);
		CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_CORRUPT);
		rr_meta_free(&in);
	}

	/* A row count far past the bound is refused before the rows are read. */
	memcpy(copy, buf, len);
	rr_put_le32(copy + head + 8, 0xFFFFFFFFu);
	rr_put_le32(copy + len - RR_META_CRC_BYTES_TEST, rr_crc32c(copy, len - RR_META_CRC_BYTES_TEST));
	CHECK(write_all(FILE_PATH, copy, len) == 0);
	rr_mem_set_limit(64u * 1024u * 1024u);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_CORRUPT);
	rr_mem_set_limit(0);
	rr_meta_free(&in);

	/* A short table: one row cut from the end. */
	memcpy(copy, buf, len);
	copy[head + 8] = 1;
	memcpy(copy + second, buf + len - RR_META_CRC_BYTES_TEST, RR_META_CRC_BYTES_TEST);
	rr_put_le32(copy + second, rr_crc32c(copy, second));
	CHECK(write_all(FILE_PATH, copy, second + RR_META_CRC_BYTES_TEST) == 0);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK && in.cert_count == 1);
	rr_meta_free(&in);
	copy[head + 8] = 2;
	rr_put_le32(copy + second, rr_crc32c(copy, second));
	CHECK(write_all(FILE_PATH, copy, second + RR_META_CRC_BYTES_TEST) == 0);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_CORRUPT);
	rr_meta_free(&in);

	CHECK(write_all(FILE_PATH, buf, len) == 0);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK && in.cert_count == 2);
	rr_meta_free(&in);
	rr_meta_free(&m);
	clean();
	return 0;
}

/* A full ACL table and a full certificate table, both at their largest rows: above 16 MiB. */
static int test_full_tables(void)
{
	static rr_acl_rule_t rules[RR_ACL_RULES_MAX];
	static rr_cert_row_t rows[RR_CERT_ROWS_MAX + 1u];
	rr_meta_t m;
	rr_meta_t in;

	for (size_t i = 0; i < RR_ACL_RULES_MAX; i++) {
		int n = snprintf(rules[i].principal, sizeof(rules[i].principal), "spiffe://x/%04zu", i);

		memset(rules[i].principal + n, 'p', RR_ACL_PRINCIPAL_MAX - (size_t) n);
		rules[i].principal[RR_ACL_PRINCIPAL_MAX] = '\0';
		memset(rules[i].topic, 't', RR_ACL_TOPIC_MAX);
		rules[i].topic[RR_ACL_TOPIC_MAX] = '\0';
		rules[i].actions = RR_ACL_PUBLISH;
	}

	for (size_t i = 0; i <= RR_CERT_ROWS_MAX; i++) {
		int n = snprintf(names[i], sizeof(names[i]), "spiffe://x/%04zu", i);

		memset(names[i] + n, 'n', RR_CERT_NAME_MAX - (size_t) n);
		rows[i] = cert(RR_CERT_KIND_LEAF, "x", 1);
		rows[i].name = names[i];
		rows[i].name_len = RR_CERT_NAME_MAX;
		rows[i].fp[0] = (uint8_t) i;
		rows[i].fp[1] = (uint8_t) (i >> 8);
	}

	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);
	rr_meta_init(&m, GROUP);
	CHECK(rr_meta_set_acl(&m, 3, rules, RR_ACL_RULES_MAX) == RR_OK);
	CHECK(rr_meta_set_certs(&m, 4, rows, RR_CERT_ROWS_MAX + 1u) == RR_ERR_INVALID);
	CHECK(rr_meta_set_certs(&m, 4, rows, RR_CERT_ROWS_MAX) == RR_OK);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);

	rr_file_t f = {.fd = -1};
	uint64_t size = 0;

	CHECK(rr_file_open(FILE_PATH, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_size(&f, &size) == RR_OK);
	rr_file_close(&f);
	CHECK(size > 16u * 1024u * 1024u && size <= RR_META_MAX_BYTES);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK);
	CHECK(in.cert_count == RR_CERT_ROWS_MAX && in.acl_count == RR_ACL_RULES_MAX);
	CHECK(same_cert(&in.certs[RR_CERT_ROWS_MAX - 1], &rows[RR_CERT_ROWS_MAX - 1]));
	rr_meta_free(&in);
	rr_meta_free(&m);
	clean();
	return 0;
}

int main(void)
{
	if (test_roundtrip() != 0 || test_invalid() != 0 || test_stale_tmp() != 0 ||
	    test_damage() != 0 || test_active_bytes() != 0 || test_topic_id_mark() != 0 ||
	    test_topic_def() != 0 || test_member_limits() != 0 || test_member_host_max() != 0 ||
	    test_settings() != 0 || test_prepared() != 0 || test_local_cursors() != 0 ||
	    test_leases() != 0 || test_retention() != 0 || test_topic_exts() != 0 ||
	    test_groups() != 0 || test_group_rows() != 0 || test_certs() != 0 ||
	    test_cert_damage() != 0 || test_full_tables() != 0) {
		clean();
		return 1;
	}

	rr_mem_stats_t s;

	rr_mem_get_total_stats(&s);

	if (s.used_bytes != 0) {
		fprintf(stderr, "FAIL leak %llu bytes\n", (unsigned long long) s.used_bytes);
		return 1;
	}

	puts("metafile: ok");
	return 0;
}
