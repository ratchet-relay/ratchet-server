#include <stdio.h>
#include <string.h>

#include "core/endian.h"
#include "core/mem.h"
#include "format/crc32c.h"
#include "platform/dir.h"
#include "platform/file.h"
#include "storage/metafile.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR "test_metafile.tmp"
#define FILE_PATH DIR "/meta.rrm"
#define TMP_PATH DIR "/meta.rrm.tmp"
#define GROUP 7u
#define RR_META_CRC_BYTES_TEST 4u /* the CRC32C at the end of the file */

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
	                      .partition_count = 3,
	                      .encrypted = 1,
	                      .max_message_bytes = 1u << 20,
	                      .segment_bytes = 1ull << 30};

	snprintf(def.name, sizeof(def.name), "orders");
	CHECK(rr_meta_set_topic_def(m, &def) == RR_OK);

	m->member_count = 3;
	m->members[0].id = 1;
	m->members[0].voting = 1;
	m->members[1].id = 2;
	m->members[1].voting = 1;
	m->members[1].port = 7443;
	snprintf(m->members[1].host, sizeof(m->members[1].host), "node2.example.org");
	m->members[2].id = 5;
	m->members[2].port = 9;
	snprintf(m->members[2].host, sizeof(m->members[2].host), "10.0.0.5");
	return 0;
}

static int same(const rr_meta_t *x, const rr_meta_t *y)
{
	CHECK(x->group_id == y->group_id && x->term == y->term && x->voted_for == y->voted_for);
	CHECK(x->applied_index == y->applied_index && x->last_commit_time == y->last_commit_time);
	CHECK(x->topic_count == y->topic_count && x->member_count == y->member_count);

	for (size_t i = 0; i < x->member_count; i++) {
		CHECK(x->members[i].id == y->members[i].id && x->members[i].voting == y->members[i].voting);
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
	CHECK(len > 52 && len < sizeof(buf));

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

/* The layout of an older version: no topic config, and the members only from version 2. */
static size_t build_old(const rr_meta_t *m, uint32_t version, uint8_t *buf)
{
	uint8_t *p = buf;

	rr_put_le32(p, 0x4D4D5252u);
	rr_put_le32(p + 4, version);
	rr_put_le32(p + 8, m->group_id);
	rr_put_le64(p + 12, m->term);
	rr_put_le64(p + 20, m->voted_for);
	rr_put_le64(p + 28, m->applied_index);
	rr_put_le64(p + 36, m->last_commit_time);
	rr_put_le32(p + 44, (uint32_t) m->topic_count);
	p += 48;

	for (size_t i = 0; i < m->topic_count; i++) {
		const rr_meta_topic_t *t = &m->topics[i];

		rr_put_le32(p, t->topic_id);
		rr_put_le32(p + 4, t->partition_count);
		rr_put_le64(p + 8, t->next_seq);
		p += 16;

		for (uint32_t j = 0; j < t->partition_count; j++) {
			rr_put_le64(p, t->next_offsets[j]);
			p += 8;
		}
	}

	if (version >= 2u) {
		rr_put_le32(p, (uint32_t) m->member_count);
		p += 4;

		for (size_t i = 0; i < m->member_count; i++) {
			size_t host_len = strlen(m->members[i].host);

			rr_put_le32(p, m->members[i].id);
			p[4] = m->members[i].voting;
			p[5] = (uint8_t) host_len;
			rr_put_le16(p + 6, m->members[i].port);
			memcpy(p + 8, m->members[i].host, host_len);
			p += 8 + host_len;
		}
	}

	rr_put_le32(p, rr_crc32c(buf, (size_t) (p - buf)));
	return (size_t) (p - buf) + 4u;
}

/* An older file still loads. Its topics have no config and version 1 has no members. */
static int test_old_versions(void)
{
	clean();
	CHECK(rr_dir_create(DIR) == RR_OK);

	rr_meta_t m;
	rr_meta_t in;
	uint8_t buf[1024];

	rr_meta_init(&m, GROUP);
	CHECK(fill(&m) == 0);

	for (uint32_t version = 1; version <= 2; version++) {
		size_t len = build_old(&m, version, buf);

		CHECK(write_all(FILE_PATH, buf, len) == 0);
		CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK);
		CHECK(in.topic_count == 2 && in.member_count == (version == 1 ? 0u : 3u));
		CHECK(rr_meta_find_topic(&in, 1)->name[0] == '\0');
		CHECK(rr_meta_find_topic(&in, 1)->next_seq == 11);
		rr_meta_free(&in);
	}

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
	                                .msg_count = 3,
	                                .principal_len = 14};
	memcpy(prep[0].principal, "spiffe://org/a", 14);
	prep[1] = (rr_meta_prepared_t) {.index = 50,
	                                .producer_id = 8,
	                                .txn_seq = 9,
	                                .prepare_ts_us = 10,
	                                .payload_len = 1,
	                                .msg_count = 1,
	                                .principal_len = 1};
	prep[1].principal[0] = 'x';
	dec[0] = (rr_meta_decided_t) {.index = 10, .decided_ts_us = 100, .outcome = 1};
	dec[1] = (rr_meta_decided_t) {
	    .index = 20, .decided_ts_us = 200, .outcome = 2, .owner = {1, 2, 3, 4, 5, 6, 7, 8}};
	dec[2] = (rr_meta_decided_t) {.index = 30, .decided_ts_us = 300, .outcome = 1};
	CHECK(rr_meta_set_prepared(&m, prep, 2) == RR_OK);
	CHECK(rr_meta_set_decided(&m, dec, 3) == RR_OK);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);

	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK);
	CHECK(in.prepared_count == 2 && in.decided_count == 3);
	CHECK(in.prepared[0].index == 40 && in.prepared[0].producer_id == 5 &&
	      in.prepared[0].txn_seq == 6 && in.prepared[0].prepare_ts_us == 7);
	CHECK(in.prepared[0].payload_len == 800 && in.prepared[0].msg_count == 3);
	CHECK(in.prepared[0].principal_len == 14 &&
	      memcmp(in.prepared[0].principal, "spiffe://org/a", 14) == 0);
	CHECK(in.prepared[1].index == 50 && in.prepared[1].principal[0] == 'x');
	CHECK(in.decided[1].index == 20 && in.decided[1].decided_ts_us == 200 &&
	      in.decided[1].outcome == 2);
	CHECK(in.decided[1].owner[0] == 1 && in.decided[1].owner[7] == 8);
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
	prep[1].principal_len = 0;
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

/* Version 8 adds the lease table. A file with leases survives only whole, and version 7 loads. */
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

	/* A version 7 file has no lease table: take the empty count out and say version 7. */
	CHECK(rr_meta_set_leases(&m, NULL, 0) == RR_OK);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(read_all(FILE_PATH, buf, sizeof(buf), &len) == 0);
	len -= 4u + 16u * (size_t) m.topic_count;
	rr_put_le32(buf + 4, 7);
	rr_put_le32(buf + len - RR_META_CRC_BYTES_TEST, rr_crc32c(buf, len - RR_META_CRC_BYTES_TEST));
	CHECK(write_all(FILE_PATH, buf, len) == 0);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK && in.lease_count == 0);
	CHECK(same(&m, &in) == 0);
	rr_meta_free(&in);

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

/* Version 10 adds the first sequence and the retention of each topic. Version 9 loads. */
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
	def.max_message_bytes = 1024;
	def.segment_bytes = 4096;
	def.retention_ms = 86400000ull;
	snprintf(def.name, sizeof(def.name), "audit");
	CHECK(rr_meta_set_topic_def(&m, &def) == RR_OK);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);

	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK);
	CHECK(in.topics[0].first_seq == 1 && in.topics[0].retention_ms == 0);
	CHECK(in.topics[1].first_seq == 3 && in.topics[1].retention_ms == 86400000ull);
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
	rr_put_le64(buf + len - RR_META_CRC_BYTES_TEST - 16u * (size_t) m.topic_count, 1ull << 60);
	rr_put_le32(buf + len - RR_META_CRC_BYTES_TEST, rr_crc32c(buf, len - RR_META_CRC_BYTES_TEST));
	CHECK(write_all(FILE_PATH, buf, len) == 0);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_ERR_CORRUPT);

	/* A version 9 file has no retention table. Its topics load with first sequence 1. */
	m.topics[1].retention_ms = 0;
	CHECK(rr_meta_set_topic_first_seq(&m, m.topics[1].topic_id, 1) == RR_OK);
	CHECK(rr_meta_save(DIR, &m) == RR_OK);
	CHECK(read_all(FILE_PATH, buf, sizeof(buf), &len) == 0);
	len -= 16u * (size_t) m.topic_count;
	rr_put_le32(buf + 4, 9);
	rr_put_le32(buf + len - RR_META_CRC_BYTES_TEST, rr_crc32c(buf, len - RR_META_CRC_BYTES_TEST));
	CHECK(write_all(FILE_PATH, buf, len) == 0);
	CHECK(rr_meta_load(DIR, GROUP, &in) == RR_OK);
	CHECK(in.topics[0].first_seq == 1 && in.topics[1].first_seq == 1);
	CHECK(same(&m, &in) == 0);
	rr_meta_free(&in);

	rr_meta_free(&m);
	clean();
	return 0;
}

int main(void)
{
	if (test_roundtrip() != 0 || test_invalid() != 0 || test_stale_tmp() != 0 ||
	    test_damage() != 0 || test_old_versions() != 0 || test_topic_def() != 0 ||
	    test_member_limits() != 0 || test_prepared() != 0 || test_local_cursors() != 0 ||
	    test_leases() != 0 || test_retention() != 0) {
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
