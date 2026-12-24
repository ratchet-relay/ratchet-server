/* SPDX-License-Identifier: AGPL-3.0-only */

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ratchet/abi/ext.h"
#include "ratchet/abi/hooks.h"
#include "ratchet/config/config_diff.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/format/acl.h"
#include "ratchet/format/block.h"
#include "ratchet/format/crc32c.h"
#include "ratchet/format/drop_payload.h"
#include "ratchet/format/ext_payload.h"
#include "ratchet/format/file_header.h"
#include "ratchet/format/setting_payload.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/dl.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/thread.h"
#include "ratchet/server/server.h"
#include "ratchet/server/snapshot.h"
#include "ratchet/server/snapshot_install.h"
#include "ratchet/server/snapshot_recv.h"
#include "ratchet/storage/extblob.h"
#include "ratchet/storage/extfile.h"
#include "ratchet/storage/idindex.h"
#include "ratchet/storage/metafile.h"
#include "ratchet/storage/segment_files.h"
#include "ratchet/storage/topic_reader.h"
#include "ratchet/storage/txlog.h"
#include "testtime.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "test_server.d"
#define SUB "sub"
#define TXLOG ROOT "/txlog"
#define GROUP_DIR TXLOG "/1"
#define META GROUP_DIR "/meta.mta"
#define KEK ROOT "/kek.bin"
#define TOPICS ROOT "/topics"
#define SEG_FILE "/00000/00000000000000000000.prt"

static rr_status_t rm_visit(const char *name, void *ctx)
{
	char path[256];

	snprintf(path, sizeof(path), "%s/%s", (const char *) ctx, name);

	if (rr_file_unlink(path) != RR_OK) {
		rr_dir_list(path, rm_visit, path);
		rr_dir_remove(path);
	}

	return RR_OK;
}

static void rm_dir(const char *path)
{
	char base[256];

	snprintf(base, sizeof(base), "%s", path);

	if (rr_dir_list(path, rm_visit, base) == RR_OK) {
		rr_dir_remove(path);
	}
}

static void clean(void)
{
	rm_dir(ROOT "/groups/1/extensions/test_leader/topics/1");
	rm_dir(ROOT "/groups/1/extensions/test_leader/topics");
	rm_dir(ROOT "/groups/1/extensions/test_leader");
	rm_dir(ROOT "/groups/1/extensions");
	rm_dir(ROOT "/groups/1");
	rm_dir(ROOT "/groups");
	rm_dir(ROOT "/extensions");
	rm_dir(TOPICS "/1/orders");
	rm_dir(TOPICS "/1/payments");
	rm_dir(TOPICS "/1/audit");
	rm_dir(TOPICS "/1");
	rm_dir(TOPICS);
	rm_dir(GROUP_DIR);
	rm_dir(TXLOG);
	rm_dir(ROOT);
}

static void make_config(rr_config_t *cfg, bool encrypted)
{
	rr_config_defaults(cfg);
	snprintf(cfg->global.txlog_dir, sizeof(cfg->global.txlog_dir), "%s", TXLOG);
	snprintf(cfg->global.kek_path, sizeof(cfg->global.kek_path), "%s", KEK);
	snprintf(cfg->global.data_dir, sizeof(cfg->global.data_dir), "%s", TOPICS);
	snprintf(cfg->global.datadir, sizeof(cfg->global.datadir), "%s", ROOT);
	cfg->global.encryption_enabled = encrypted;
	cfg->topic_defaults.encryption_enabled = encrypted;
	cfg->global.txlog_file_bytes = 4ull << 20;
	rr_log_set_level(RR_LOG_ERROR);
}

static int meta_exists(void)
{
	rr_file_t f;

	if (rr_file_open(META, RR_FILE_READ, &f) != RR_OK) {
		return 0;
	}

	rr_file_close(&f);
	return 1;
}

/* Start, stop and start again, with and without encryption. */
/* Tick a node until it leads the default group: it opens once the founding list is applied. */
static int default_ready(rr_server_t *srv)
{
	for (int t = 0; t < 5000 && !rr_server_is_leader(srv, RR_GROUP_DEFAULT_ID); t++) {
		CHECK(rr_server_tick(srv) == RR_OK);
		rr_clock_sleep_ms(1);
	}

	CHECK(rr_server_is_leader(srv, RR_GROUP_DEFAULT_ID));
	return 0;
}

static int test_start_twice(bool encrypted)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, encrypted);

	if (encrypted) {
		CHECK(rr_crypto_create_kek(KEK) == RR_OK);
	}

	CHECK(rr_server_create(&cfg, &srv) == RR_OK && srv != NULL);
	CHECK(default_ready(srv) == 0 && meta_exists());
	rr_server_destroy(srv);

	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK && srv != NULL);
	rr_server_destroy(srv);
	return 0;
}

static int test_refuse_to_start(void)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);

	/* A missing KEK file stops the start. */
	make_config(&cfg, true);
	CHECK(rr_server_create(&cfg, &srv) == RR_ERR_NOT_FOUND && srv == NULL);

	/* A standalone node with no saved list founds itself as the only voter. */
	make_config(&cfg, false);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK && srv != NULL);
	CHECK(default_ready(srv) == 0);
	rr_server_destroy(srv);
	srv = NULL;
	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);

	make_config(&cfg, false);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK && default_ready(srv) == 0);
	rr_server_destroy(srv);

	/* A restart uses the saved member list. */
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	rr_server_destroy(srv);

	/* A damaged metadata file of a data group holds that group out: the node starts. */
	rr_file_t f;

	CHECK(rr_file_open(META, RR_FILE_WRITE, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, "x", 1, 20) == RR_OK);
	rr_file_close(&f);
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK && srv != NULL);
#ifdef RR_TEST_HOOKS
	static rr_server_test_group_t tg;

	CHECK(rr_server_test_group(srv, 1, &tg) == RR_ERR_NOT_FOUND);
#endif
	rr_server_destroy(srv);
	return 0;
}

/* server_role decides whether the node starts. */
static int test_role_checks(void)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);

	/* A clustered node needs a node certificate, empty or unreadable. */
	make_config(&cfg, false);
	cfg.global.server_role = RR_ROLE_CLUSTERED;
	CHECK(rr_server_create(&cfg, &srv) == RR_ERR_INVALID && srv == NULL);
	snprintf(cfg.global.tls_cert_path, sizeof(cfg.global.tls_cert_path), "%s/missing.crt", ROOT);
	CHECK(rr_server_create(&cfg, &srv) == RR_ERR_INVALID && srv == NULL);

	/* The read replica role is not built. */
	make_config(&cfg, false);
	cfg.global.server_role = RR_ROLE_READ_REPLICA;
	CHECK(rr_server_create(&cfg, &srv) == RR_ERR_INVALID && srv == NULL);

	clean();
	return 0;
}

static int copy_file(const char *from, const char *to)
{
	FILE *in = fopen(from, "rb");
	FILE *out = fopen(to, "wb");
	char buf[4096];
	size_t n;
	int ok = in != NULL && out != NULL;

	while (ok && (n = fread(buf, 1, sizeof(buf), in)) > 0) {
		ok = fwrite(buf, 1, n, out) == n;
	}

	if (in != NULL) {
		fclose(in);
	}

	if (out != NULL) {
		ok = fclose(out) == 0 && ok;
	}

	return ok;
}

/* Put an older saved state back, as a crash before the next checkpoint leaves it. */
static int old_meta(const char *from)
{
	CHECK(copy_file(from, META) == 1);

	/* A state from before the first saved member list is from before the held mark too. */
	rr_status_t st = rr_file_unlink(TXLOG "/1.held");

	CHECK(st == RR_OK || st == RR_ERR_NOT_FOUND);
	return 0;
}

/* Tick until the node has applied index. The test thread is the Raft thread. */
static int run_to(rr_server_t *srv, uint64_t index)
{
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID) < index) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < 5000000u);
	}

	return 0;
}

/* Tick until the cluster group has applied index. */
static int run_cluster(rr_server_t *srv, uint64_t index)
{
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (rr_server_applied_index(srv, RR_GROUP_CLUSTER_ID) < index) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < 5000000u);
	}

	return 0;
}

/* Run until the topic change of the cluster log entry has reached the data group. */
static int run_topic(rr_server_t *srv, uint64_t index, uint32_t id)
{
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (!rr_server_topic_settled(srv, index, id)) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < 5000000u);
	}

	return 0;
}

static int commit_n(rr_server_t *srv, uint64_t first_seq, uint64_t n, uint64_t *last_index)
{
	for (uint64_t i = 0; i < n; i++) {
		rr_txn_payload_t p = {0};

		p.producer_id = 1;
		p.txn_seq = first_seq + i;
		CHECK(rr_server_commit(srv, RR_GROUP_DEFAULT_ID, &p, last_index) == RR_OK);
	}

	return 0;
}

static int test_commit_and_restart(void)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	uint64_t index = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);

	CHECK(rr_server_create(&cfg, &srv) == RR_OK && default_ready(srv) == 0);
	CHECK(rr_server_is_leader(srv, RR_GROUP_DEFAULT_ID) &&
	      rr_server_term(srv, RR_GROUP_DEFAULT_ID) == 1 &&
	      rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID) == 1);
	CHECK(copy_file(META, ROOT "/meta.old") == 1);
	CHECK(commit_n(srv, 1, 20, &index) == 0 && index == 21);
	CHECK(run_to(srv, 21) == 0);
	rr_server_destroy(srv);

	/* A clean stop saved a checkpoint. A new term appends one no-op. */
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_term(srv, RR_GROUP_DEFAULT_ID) == 2 &&
	      rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID) == 22);
	CHECK(commit_n(srv, 21, 5, &index) == 0 && index == 27);
	CHECK(run_to(srv, 27) == 0);
	rr_server_destroy(srv);

	/* A crash before any checkpoint: the old file, the whole log replays through consensus. */
	CHECK(old_meta(ROOT "/meta.old") == 0);
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_term(srv, RR_GROUP_DEFAULT_ID) == 3 &&
	      rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID) == 28);
	rr_server_destroy(srv);
	return 0;
}

/* The cluster group runs beside the data group and keeps its own term and log. */
#ifdef RR_TEST_HOOKS
static int tick_for(rr_server_t *srv, uint64_t ms);

static rr_topic_def_t orders_def(uint32_t id)
{
	rr_topic_def_t d = {.topic_id = id,
	                    .group_id = 1,
	                    .partition_count = 1,
	                    .max_message_bytes = 1u << 20,
	                    .segment_bytes = 1ull << 20,
	                    .retention_ms = 60000};

	snprintf(d.name, sizeof(d.name), "orders");
	return d;
}

/*
 * The group stops at the valid entry instead of applying it. The cluster group stops the node; a
 * data group is held out and the node goes on.
 */
static int refuses(uint32_t group, uint8_t kind, const uint8_t *payload, size_t len)
{
	static rr_config_t cfg;
	static rr_server_test_group_t probe;
	rr_server_t *srv = NULL;
	rr_status_t st = RR_OK;
	uint64_t index = 0;
	uint64_t applied = 0;
	bool open = true;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK && default_ready(srv) == 0);
	CHECK(rr_server_test_propose(srv, group, kind, payload, len, &index) == RR_OK);

	for (int t = 0; t < 5000 && st == RR_OK && open && applied < index; t++) {
		st = rr_server_tick(srv);
		open = rr_server_test_group(srv, group, &probe) == RR_OK;
		applied = open ? probe.applied : applied;
		rr_clock_sleep_ms(1);
	}

	if (group == RR_GROUP_CLUSTER_ID) {
		CHECK(st == RR_ERR_IO && applied < index);
	} else {
		CHECK(st == RR_OK && !open && applied < index);

		for (int t = 0; t < 100; t++) {
			CHECK(rr_server_tick(srv) == RR_OK);
			rr_clock_sleep_ms(1);
		}

		CHECK(rr_server_test_group(srv, group, &probe) != RR_OK);
	}

	rr_server_destroy(srv);
	return 0;
}

/* The cluster group holds no message state, and the data group holds no ACLs or topic changes. */
static int groups_refuse_kinds(void)
{
	static rr_acl_change_t change;
	static uint8_t acl[RR_ACL_PAYLOAD_MAX_BYTES];
	uint8_t topic[RR_TOPIC_PAYLOAD_MAX_BYTES];
	uint8_t attach[RR_TOPIC_ATTACH_MAX_BYTES];
	rr_topic_def_t d = orders_def(1);
	size_t len = 0;

	d.settings_version = 1;
	d.ext_version = 1;
	CHECK(rr_topic_attach_encode(&d, attach, &len) == RR_OK);
	CHECK(refuses(RR_GROUP_CLUSTER_ID, RR_TXLOG_TOPIC_ATTACH, attach, len) == 0);

	CHECK(rr_topic_payload_encode(&d, topic, &len) == RR_OK);
	CHECK(refuses(1, RR_TXLOG_TOPIC_CREATE, topic, len) == 0);

	change.count = 1;
	change.rows[0].op = RR_ACL_OP_ADD;
	change.rows[0].rule.actions = RR_ACL_PUBLISH;
	snprintf(change.rows[0].rule.principal, sizeof(change.rows[0].rule.principal), "spiffe://a/b");
	snprintf(change.rows[0].rule.topic, sizeof(change.rows[0].rule.topic), "orders");
	CHECK(rr_acl_payload_encode(&change, acl, &len) == RR_OK);
	CHECK(refuses(1, RR_TXLOG_ACL, acl, len) == 0);
	return 0;
}

/* A topic is dropped and made again before the data group follows: the old one goes first. */
static int follow_drops_first(void)
{
	static rr_config_t cfg;
	uint8_t drop[RR_DROP_PAYLOAD_MAX_BYTES];
	uint8_t create[RR_TOPIC_CREATE_MAX_BYTES];
	rr_drop_t old = {.topic_id = 1, .name = "orders"};
	rr_topic_def_t again = orders_def(2);
	rr_server_topic_spec_t spec = {.name = "orders", .partition_count = 1};
	rr_server_t *srv = NULL;
	uint64_t index = 0;
	uint32_t id = 0;
	size_t drop_len = 0;
	size_t create_len = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_topic_create(srv, &spec, &id, &index) == RR_OK && id == 1);
	CHECK(run_topic(srv, index, id) == 0);

	CHECK(rr_drop_encode(&old, drop, &drop_len) == RR_OK);
	CHECK(rr_topic_create_encode(&again, "", create, &create_len) == RR_OK);
	CHECK(rr_server_test_propose(srv, RR_GROUP_CLUSTER_ID, RR_TXLOG_TOPIC_DROP, drop, drop_len,
	                             &index) == RR_OK);
	CHECK(rr_server_test_propose(srv, RR_GROUP_CLUSTER_ID, RR_TXLOG_TOPIC_CREATE, create,
	                             create_len, &index) == RR_OK);
	CHECK(run_topic(srv, index, 2) == 0);
	CHECK(rr_server_topic_find(srv, "orders", &id) == RR_OK && id == 2);
	rr_server_destroy(srv);
	return 0;
}

static int same_blob(const char *base, uint32_t id, const char *ext, uint8_t fill, size_t want)
{
	uint8_t *got = NULL;
	size_t len = 0;

	CHECK(rr_extblob_read(base, id, ext, NULL, &got, &len) == RR_OK);
	CHECK(len == want && got[0] == fill && got[len - 1] == fill);
	rr_free(got);
	return 0;
}

/* Two blobs change before the data group follows: it takes one change at a time. */
static int follow_blobs(void)
{
	enum { BLOB = 1000 };

	static rr_config_t cfg;
	static uint8_t blob[BLOB];
	static uint8_t payload[BLOB + 4096];
	static const char *const names[2] = {"alpha", "beta"};
	rr_server_topic_spec_t spec = {.name = "orders", .partition_count = 1};
	rr_server_t *srv = NULL;
	uint64_t index = 0;
	uint32_t id = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_topic_create(srv, &spec, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);

	for (uint32_t i = 0; i < 2; i++) {
		rr_ext_change_t c = {.topic_id = id, .expected_version = i + 1u, .topic_name = "orders"};
		size_t len = 0;

		memset(blob, (int) i + 1, sizeof(blob));

		for (uint32_t k = 0; k <= i; k++) {
			snprintf(c.rows[k].ext.name, sizeof(c.rows[k].ext.name), "%s", names[k]);
			c.rows[k].ext.flags = k < i ? RR_TOPIC_EXT_KEEP_BLOB : 0;
			c.rows[k].blob = k < i ? NULL : blob;
			c.rows[k].blob_len = k < i ? 0 : BLOB;
			c.count++;
		}

		CHECK(rr_ext_change_size(&c) <= sizeof(payload));
		CHECK(rr_ext_change_encode(&c, payload, &len) == RR_OK);
		CHECK(rr_server_test_propose(srv, RR_GROUP_CLUSTER_ID, RR_TXLOG_TOPIC_EXT, payload, len,
		                             &index) == RR_OK);
	}

	CHECK(run_topic(srv, index, id) == 0);

	for (uint32_t i = 0; i < 2; i++) {
		CHECK(same_blob(ROOT "/groups/1", id, names[i], (uint8_t) (i + 1u), BLOB) == 0);
		CHECK(same_blob(ROOT "/cluster", id, names[i], (uint8_t) (i + 1u), BLOB) == 0);
	}

	/* A drop deletes both copies. */
	CHECK(rr_server_topic_drop(srv, "orders", &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);

	for (uint32_t i = 0; i < 2; i++) {
		uint8_t *got = NULL;
		size_t len = 0;

		CHECK(rr_extblob_read(ROOT "/groups/1", id, names[i], NULL, &got, &len) ==
		      RR_ERR_NOT_FOUND);
		CHECK(rr_extblob_read(ROOT "/cluster", id, names[i], NULL, &got, &len) == RR_ERR_NOT_FOUND);
	}

	rr_server_destroy(srv);
	return 0;
}

/* The cluster copy of a blob is lost: that topic waits, and a later topic still opens. */
static int follow_unreadable(void)
{
	static rr_config_t cfg;
	static const uint8_t blob[4] = {1, 2, 3, 4};
	uint8_t payload[512];
	rr_server_topic_spec_t spec = {.name = "orders", .partition_count = 1};
	rr_server_t *srv = NULL;
	uint64_t index = 0;
	uint32_t id = 0;
	uint32_t other = 0;
	size_t len = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_topic_create(srv, &spec, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);

	/* One blob follows per tick, so the second one is not read yet when both are applied. */
	for (uint32_t i = 0; i < 2; i++) {
		rr_ext_change_t c = {.topic_id = id, .expected_version = i + 1u, .topic_name = "orders"};

		for (uint32_t k = 0; k <= i; k++) {
			snprintf(c.rows[k].ext.name, sizeof(c.rows[k].ext.name), "%s",
			         k == 0 ? "alpha" : "beta");
			c.rows[k].ext.flags = k < i ? RR_TOPIC_EXT_KEEP_BLOB : 0;
			c.rows[k].blob = k < i ? NULL : blob;
			c.rows[k].blob_len = k < i ? 0 : sizeof(blob);
			c.count++;
		}

		CHECK(rr_ext_change_size(&c) <= sizeof(payload));
		CHECK(rr_ext_change_encode(&c, payload, &len) == RR_OK);
		CHECK(rr_server_test_propose(srv, RR_GROUP_CLUSTER_ID, RR_TXLOG_TOPIC_EXT, payload, len,
		                             &index) == RR_OK);
	}

	while (rr_server_applied_index(srv, RR_GROUP_CLUSTER_ID) < index) {
		CHECK(rr_server_tick(srv) == RR_OK);
	}

	const uint64_t changed = index;

	CHECK(rr_extblob_remove(ROOT "/cluster", id, "beta") == RR_OK);
	spec.name = "bills";
	CHECK(rr_server_topic_create(srv, &spec, &other, &index) == RR_OK);
	CHECK(run_topic(srv, index, other) == 0);
	CHECK(!rr_server_topic_settled(srv, changed, id));

	/* The file is back, and the change follows. */
	CHECK(rr_extblob_write(ROOT "/cluster", id, "beta", NULL, blob, sizeof(blob)) == RR_OK);
	CHECK(run_topic(srv, changed, id) == 0);
	rr_server_destroy(srv);
	return 0;
}

/* Set one cluster setting through the log, and wait until it is applied. */
static int set_setting(rr_server_t *srv, uint16_t key, uint64_t value)
{
	rr_setting_change_t c = {.key = key, .value = value};
	uint8_t payload[RR_SETTING_PAYLOAD_BYTES];
	uint64_t index = 0;

	CHECK(rr_setting_encode(&c, payload) == RR_OK);
	CHECK(rr_server_test_propose(srv, RR_GROUP_CLUSTER_ID, RR_TXLOG_SETTING, payload,
	                             sizeof(payload), &index) == RR_OK);

	for (int t = 0; t < 5000 && rr_server_applied_index(srv, RR_GROUP_CLUSTER_ID) < index; t++) {
		CHECK(rr_server_tick(srv) == RR_OK);
		rr_clock_sleep_ms(1);
	}

	CHECK(rr_server_applied_index(srv, RR_GROUP_CLUSTER_ID) >= index);
	return 0;
}

static int set_two(rr_config_t *cfg, rr_server_t **srv)
{
	CHECK(rr_server_create(cfg, srv) == RR_OK);
	CHECK(set_setting(*srv, RR_NET_SETTING_MAX_INFLIGHT_APPENDS, 77) == 0);
	CHECK(set_setting(*srv, RR_NET_SETTING_MAX_FRAME_BYTES, 2u << 20) == 0);
	return 0;
}

static int change_acl(rr_server_t *srv, uint8_t op, uint64_t version)
{
	static rr_acl_change_t c;
	uint64_t index = 0;

	memset(&c, 0, sizeof(c));
	c.expected_version = version;
	c.count = 1;
	c.rows[0].op = op;
	c.rows[0].rule.actions = RR_ACL_PUBLISH;
	snprintf(c.rows[0].rule.principal, sizeof(c.rows[0].rule.principal), "spiffe://a/b");
	snprintf(c.rows[0].rule.topic, sizeof(c.rows[0].rule.topic), "orders");

	rr_status_t st = RR_ERR_TIMEOUT;

	for (int t = 0; t < 5000 && st == RR_ERR_TIMEOUT; t++) {
		CHECK(rr_server_tick(srv) == RR_OK);
		st = rr_server_acl_change(srv, &c, &index);
		rr_clock_sleep_ms(1);
	}

	CHECK(st == RR_OK && index > 0);

	while (rr_server_applied_index(srv, RR_GROUP_CLUSTER_ID) < index) {
		CHECK(rr_server_tick(srv) == RR_OK);
		rr_clock_sleep_ms(1);
	}

	return 0;
}

static int grant_and_revoke(rr_config_t *cfg, rr_server_t **srv)
{
	CHECK(rr_server_create(cfg, srv) == RR_OK);
	CHECK(change_acl(*srv, RR_ACL_OP_ADD, 0) == 0);
	CHECK(change_acl(*srv, RR_ACL_OP_REMOVE, 1) == 0);
	return 0;
}

/* A node that crashes after a revocation must not start with the old rule. */
static int revocation_survives_crash(void)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	rr_meta_t m;
	int status = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);

	pid_t pid = fork();

	CHECK(pid >= 0);

	if (pid == 0) {
		_exit(grant_and_revoke(&cfg, &srv));
	}

	CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
	CHECK(rr_meta_load(TXLOG "/0", 0, &m) == RR_OK);
	CHECK(m.acl_version == 2 && m.acl_count == 0);
	rr_meta_free(&m);

	/* The log replays nothing over the saved table. */
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 200) == 0);
	CHECK(rr_server_acl_version(srv) == 2);
	CHECK(!rr_server_authorize(srv, "spiffe://a/b", "orders", RR_ACL_PUBLISH));
	rr_server_destroy(srv);
	return 0;
}

/* The saved value of a cluster setting, 0 when it is not saved. */
static uint64_t saved_setting(uint16_t key)
{
	rr_meta_t m;
	uint64_t value = 0;

	if (rr_meta_load(TXLOG "/0", 0, &m) != RR_OK) {
		return 0;
	}

	for (size_t i = 0; i < m.setting_count; i++) {
		if (m.settings[i].key == key) {
			value = m.settings[i].value;
		}
	}

	rr_meta_free(&m);
	return value;
}

/* Settings survive a restart, and a crash that skips the save at close. */
static int settings_survive(bool crash)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);

	if (crash) {
		int status = 0;
		pid_t pid = fork();

		CHECK(pid >= 0);

		if (pid == 0) {
			_exit(set_two(&cfg, &srv));
		}

		CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
	} else {
		CHECK(set_two(&cfg, &srv) == 0);
		rr_server_destroy(srv);
		srv = NULL;
	}

	/* The start reads the frame size from the file, before the log is replayed. */
	CHECK(saved_setting(RR_NET_SETTING_MAX_FRAME_BYTES) == 2u << 20);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 200) == 0);
	rr_server_destroy(srv);
	CHECK(saved_setting(RR_NET_SETTING_MAX_INFLIGHT_APPENDS) == 77);
	CHECK(saved_setting(RR_NET_SETTING_MAX_FRAME_BYTES) == 2u << 20);
	return 0;
}

/*
 * Every cluster checkpoint after the first runs out of memory while it copies the captured state,
 * then a setting saves the cluster state. The caller leaves without a stop, as a crash does.
 */
static int set_after_failed_fill(rr_config_t *cfg, rr_server_t **srv)
{
	rr_server_topic_spec_t spec = {.name = "orders", .partition_count = 1};
	const uint64_t offset = 0;
	rr_mem_stats_t before;
	rr_mem_stats_t after;
	rr_meta_t probe;
	rr_meta_t saved;
	uint32_t id = 0;
	uint64_t index = 0;

	CHECK(rr_server_create(cfg, srv) == RR_OK && default_ready(*srv) == 0);
	CHECK(tick_for(*srv, 300) == 0);

	/* No checkpoint runs until the limit is set. */
	rr_server_test_clock_hold(true);
	CHECK(rr_server_topic_create(*srv, &spec, &id, &index) == RR_OK);
	CHECK(run_topic(*srv, index, id) == 0);

	/* The capture and its copy are each one image with the topic: allow one and a half of them. */
	rr_mem_get_stats(RR_MEM_TXLOG, &before);
	CHECK(rr_meta_load(TXLOG "/0", RR_GROUP_CLUSTER_ID, &probe) == RR_OK);
	CHECK(probe.topic_count == 0);
	CHECK(rr_meta_set_topic(&probe, 1, 1, 1, &offset) == RR_OK);
	rr_mem_get_stats(RR_MEM_TXLOG, &after);
	rr_meta_free(&probe);

	uint64_t image = after.used_bytes - before.used_bytes;

	rr_mem_set_tag_limit(RR_MEM_TXLOG, before.used_bytes + image + image / 2u);
	rr_server_test_clock_hold(false);
	CHECK(tick_for(*srv, 300) == 0);
	rr_mem_get_stats(RR_MEM_TXLOG, &after);
	CHECK(after.denied_calls > before.denied_calls);
	CHECK(set_setting(*srv, RR_NET_SETTING_MAX_INFLIGHT_APPENDS, 77) == 0);
	rr_mem_set_tag_limit(RR_MEM_TXLOG, 0);

	/* A saved topic means that a checkpoint worked, and the case shows nothing. */
	CHECK(rr_meta_load(TXLOG "/0", RR_GROUP_CLUSTER_ID, &saved) == RR_OK);
	CHECK(saved.topic_count == 0);
	rr_meta_free(&saved);
	return 0;
}

/* A setting never saves a half-filled checkpoint: the entries before it are applied again. */
static int setting_after_failed_fill(void)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	uint32_t id = 0;
	int status = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	cfg.global.checkpoint_interval_ms = 50;

	pid_t pid = fork();

	CHECK(pid >= 0);

	if (pid == 0) {
		_exit(set_after_failed_fill(&cfg, &srv));
	}

	CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
	CHECK(saved_setting(RR_NET_SETTING_MAX_INFLIGHT_APPENDS) == 77);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK && default_ready(srv) == 0);

	/* The data group has the topic at the start, and drops it when the cluster group lost it. */
	CHECK(rr_server_topic_find(srv, "orders", &id) == RR_OK);
	CHECK(run_topic(srv, 0, id) == 0);
	CHECK(rr_server_topic_find(srv, "orders", &id) == RR_OK);
	rr_server_destroy(srv);
	return 0;
}
#endif

static int test_cluster_group(void)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_term(srv, RR_GROUP_CLUSTER_ID) == 1 &&
	      rr_server_applied_index(srv, RR_GROUP_CLUSTER_ID) == 1);
	rr_server_destroy(srv);

	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_term(srv, RR_GROUP_CLUSTER_ID) == 2 &&
	      rr_server_applied_index(srv, RR_GROUP_CLUSTER_ID) == 2);
	rr_server_destroy(srv);
#ifdef RR_TEST_HOOKS
	CHECK(revocation_survives_crash() == 0);
	CHECK(groups_refuse_kinds() == 0 && follow_drops_first() == 0);
	CHECK(follow_blobs() == 0 && follow_unreadable() == 0);
	CHECK(settings_survive(false) == 0 && settings_survive(true) == 0);
	CHECK(setting_after_failed_fill() == 0);
#endif
	return 0;
}

static int create_topic(rr_server_t *srv, const char *name, uint32_t parts, uint32_t *id)
{
	rr_server_topic_spec_t spec = {0};
	uint64_t index = 0;

	spec.name = name;
	spec.partition_count = parts;
	CHECK(rr_server_topic_create(srv, &spec, id, &index) == RR_OK);
	CHECK(run_topic(srv, index, *id) == 0);
	return 0;
}

static int commit_to_topic(rr_server_t *srv, uint32_t topic_id, uint8_t key, uint64_t seq)
{
	static const uint8_t value[1] = {7};
	rr_txn_msg_t m = {0};
	rr_txn_payload_t p = {0};
	uint64_t index = 0;

	m.topic_id = topic_id;
	memset(m.rec.idem_key, key, RR_IDEM_KEY_BYTES);
	m.rec.value = value;
	m.rec.value_len = 1;
	p.producer_id = 1;
	p.txn_seq = seq;
	p.msgs = &m;
	p.msg_count = 1;
	CHECK(rr_server_commit(srv, RR_GROUP_DEFAULT_ID, &p, &index) == RR_OK);
	CHECK(run_to(srv, index) == 0);
	return 0;
}

static int topic_rules(rr_server_t *srv, bool encrypted)
{
	rr_server_topic_spec_t spec = {0};
	uint32_t id = 0;
	uint64_t index = 0;

	spec.name = "orders";
	spec.partition_count = 2;
	CHECK(rr_server_topic_find(srv, "orders", &id) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_topic_create(srv, &spec, &id, &index) == RR_OK && id == 1);

	/* The first create is not applied yet, so the node does not take a second one. */
	rr_server_topic_spec_t second = {.name = "payments"};

	CHECK(rr_server_topic_create(srv, &second, &id, &index) == RR_ERR_TIMEOUT);
	CHECK(run_topic(srv, index, id) == 0);
	CHECK(rr_server_topic_find(srv, "orders", &id) == RR_OK && id == 1);
	CHECK(rr_server_topic_create(srv, &spec, &id, &index) == RR_ERR_EXISTS);

	rr_server_topic_spec_t bad = {.name = "../x"};

	CHECK(rr_server_topic_create(srv, &bad, &id, &index) == RR_ERR_INVALID);
	bad.name = "__cursors";
	CHECK(rr_server_topic_create(srv, &bad, &id, &index) == RR_ERR_INVALID);
	bad.name = NULL;
	CHECK(rr_server_topic_create(srv, &bad, &id, &index) == RR_ERR_INVALID);
	bad.name = "audit";
	bad.segment_bytes = 15ull << 20;
	CHECK(rr_server_topic_create(srv, &bad, &id, &index) == RR_ERR_INVALID);
	bad.segment_bytes = 0;
	bad.encryption = 9;
	CHECK(rr_server_topic_create(srv, &bad, &id, &index) == RR_ERR_INVALID);
	bad.encryption = encrypted ? RR_SERVER_TOPIC_ENC_DEFAULT : RR_SERVER_TOPIC_ENC_ON;
	CHECK(rr_server_topic_create(srv, &bad, &id, &index) == (encrypted ? RR_OK : RR_ERR_INVALID));

	if (encrypted) {
		CHECK(id == 2 && run_topic(srv, index, id) == 0);
	}

	return 0;
}

static int test_topics(bool encrypted)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	uint32_t id = 0;
	rr_meta_t m;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, encrypted);

	if (encrypted) {
		CHECK(rr_crypto_create_kek(KEK) == RR_OK);
	}

	CHECK(rr_server_create(&cfg, &srv) == RR_OK && default_ready(srv) == 0);
	CHECK(copy_file(META, ROOT "/meta.old") == 1);
	CHECK(topic_rules(srv, encrypted) == 0);
	CHECK(commit_to_topic(srv, 1, 1, 1) == 0);
	CHECK(create_topic(srv, "payments", 1, &id) == 0 && id == (encrypted ? 3u : 2u));
	rr_server_destroy(srv);

	/* The checkpoint holds the topics with their config, and the first message of orders. */
	CHECK(rr_meta_load(GROUP_DIR, 1, &m) == RR_OK);
	CHECK(m.topic_count == (encrypted ? 3u : 2u));

	rr_topic_def_t def;

	CHECK(rr_meta_topic_def(rr_meta_find_topic(&m, 1), &def));
	CHECK(strcmp(def.name, "orders") == 0 && def.partition_count == 2 &&
	      def.encrypted == encrypted);
	CHECK(rr_meta_find_topic(&m, 1)->next_seq == 2);
	rr_meta_free(&m);

	/* A restart opens the topics from the checkpoint and keeps creating ids upward. */
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_topic_find(srv, "orders", &id) == RR_OK && id == 1);
	CHECK(rr_server_topic_find(srv, "payments", &id) == RR_OK);
	CHECK(commit_to_topic(srv, 1, 2, 2) == 0);
	CHECK(create_topic(srv, "audit-2", 1, &id) == 0 && id == (encrypted ? 4u : 3u));
	rr_server_destroy(srv);
	rm_dir(TOPICS "/1/audit-2");

	/* A crash before any checkpoint: the log creates the topics again over the files. */
	CHECK(old_meta(ROOT "/meta.old") == 0);
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_topic_find(srv, "orders", &id) == RR_OK && id == 1);
	CHECK(rr_server_topic_find(srv, "payments", &id) == RR_OK);
	rr_server_destroy(srv);
	rm_dir(TOPICS "/1/audit-2");
	return 0;
}

static int file_exists(const char *path)
{
	rr_file_t f;

	if (rr_file_open(path, RR_FILE_READ, &f) != RR_OK) {
		return 0;
	}

	rr_file_close(&f);
	return 1;
}

/* Tick until path is gone: the store takes a dropped topic's files away after the entry. */
static int tick_until_gone(rr_server_t *srv, const char *path)
{
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (file_exists(path)) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < 5000000u);
	}

	return 0;
}

static int check_partitions(uint32_t topic_id, uint32_t want)
{
	rr_meta_t m;
	const rr_meta_topic_t *t;

	CHECK(rr_meta_load(GROUP_DIR, 1, &m) == RR_OK);
	t = rr_meta_find_topic(&m, topic_id);
	CHECK(t != NULL && t->partition_count == want);
	rr_meta_free(&m);
	return 0;
}

/* A topic keeps the settings it was created with. A new [topic_defaults] only seeds new topics. */
static int test_topic_settings_frozen(void)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	uint32_t id = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	cfg.topic_defaults.partitions = 2;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK && default_ready(srv) == 0);
	CHECK(copy_file(META, ROOT "/meta.old") == 1);
	CHECK(create_topic(srv, "orders", 0, &id) == 0 && id == 1);
	CHECK(commit_to_topic(srv, 1, 1, 1) == 0);
	rr_server_destroy(srv);
	CHECK(check_partitions(1, 2) == 0);

	/* The default grows from 2 to 8: orders stays at 2, the next topic gets 8. */
	cfg.topic_defaults.partitions = 8;
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(create_topic(srv, "payments", 0, &id) == 0 && id == 2);
	CHECK(commit_to_topic(srv, 1, 2, 2) == 0);
	rr_server_destroy(srv);
	CHECK(check_partitions(1, 2) == 0 && check_partitions(2, 8) == 0);
	CHECK(file_exists(TOPICS "/1/orders/00001/00000000000000000000.prt"));
	CHECK(!file_exists(TOPICS "/1/orders/00002/00000000000000000000.prt"));

	/* The default shrinks to 1, and a replay from the old checkpoint still uses the log. */
	cfg.topic_defaults.partitions = 1;
	CHECK(old_meta(ROOT "/meta.old") == 0);
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_topic_find(srv, "payments", &id) == RR_OK && id == 2);
	rr_server_destroy(srv);
	CHECK(check_partitions(1, 2) == 0 && check_partitions(2, 8) == 0);
	CHECK(!file_exists(TOPICS "/1/payments/00008/00000000000000000000.prt"));
	return 0;
}

static int put_back_files(void)
{
	CHECK(rr_dir_create_all(TOPICS "/1/orders/00000") == RR_OK);
	CHECK(copy_file(ROOT "/seg.pre", TOPICS "/1/orders" SEG_FILE) == 1);
	return 0;
}

/*
 * Crashes after the TOPIC_DROP entry is durable. Before the checkpoint is saved the old checkpoint
 * still names the topic and its files are there: the log drops it again at start. After the
 * checkpoint the files may be left behind: the node starts without the topic.
 */
static int test_topic_drop_crash(void)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	uint32_t id = 0;
	uint64_t index = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(create_topic(srv, "orders", 1, &id) == 0 && id == 1);
	CHECK(commit_to_topic(srv, 1, 1, 1) == 0);
	rr_server_destroy(srv);
	CHECK(copy_file(META, ROOT "/meta.pre") == 1);
	CHECK(copy_file(TOPICS "/1/orders" SEG_FILE, ROOT "/seg.pre") == 1);

	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_topic_drop(srv, "orders", &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);
	CHECK(rr_server_topic_find(srv, "orders", &id) == RR_ERR_NOT_FOUND);
	CHECK(tick_until_gone(srv, TOPICS "/1/orders" SEG_FILE) == 0);
	rr_server_destroy(srv);

	/* The old checkpoint and the files are back: the entry in the log removes the topic again. */
	CHECK(old_meta(ROOT "/meta.pre") == 0);
	CHECK(put_back_files() == 0);
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_topic_find(srv, "orders", &id) == RR_ERR_NOT_FOUND);
	CHECK(tick_until_gone(srv, TOPICS "/1/orders" SEG_FILE) == 0);
	rr_server_destroy(srv);

	/* The checkpoint without the topic is saved and the files are still on disk: start removes
	 * them. */
	CHECK(put_back_files() == 0);
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_topic_find(srv, "orders", &id) == RR_ERR_NOT_FOUND);
	CHECK(!file_exists(TOPICS "/1/orders" SEG_FILE));

	/* A new topic of the same name starts clean, with a new id. */
	CHECK(create_topic(srv, "orders", 1, &id) == 0 && id == 2);
	rr_server_destroy(srv);
	rm_dir(TOPICS "/1/orders");
	return 0;
}

/* A topic file that the checkpoint says held messages is lost data: its group is held out. */
static int test_topic_file_lost(void)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	uint32_t id = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(create_topic(srv, "orders", 1, &id) == 0 && id == 1);
	CHECK(commit_to_topic(srv, 1, 1, 1) == 0);
	rr_server_destroy(srv);

	CHECK(rr_file_unlink(TOPICS "/1/orders" SEG_FILE) == RR_OK);
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK && srv != NULL);
#ifdef RR_TEST_HOOKS
	static rr_server_test_group_t tg;

	CHECK(rr_server_test_group(srv, 1, &tg) == RR_ERR_NOT_FOUND);
#endif
	rr_server_destroy(srv);
	return 0;
}

typedef struct logfiles {
	size_t count;
	unsigned long long first;
} logfiles_t;

static rr_status_t logfiles_visit(const char *name, void *ctx)
{
	logfiles_t *l = ctx;
	unsigned long long v = 0;

	if (strncmp(name, "log-", 4) == 0 && sscanf(name + 4, "%llu", &v) == 1) {
		l->count++;

		if (l->first == 0 || v < l->first) {
			l->first = v;
		}
	}

	return RR_OK;
}

static logfiles_t log_files(void)
{
	logfiles_t l = {0, 0};

	rr_dir_list(GROUP_DIR, logfiles_visit, &l);
	return l;
}

/* Tick for ms so the checkpoint timer fires and the flusher runs the compaction. */
static int tick_for(rr_server_t *srv, uint64_t ms)
{
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	do {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK);
	} while (now - start < ms * 1000u);

	return 0;
}

/* One slow save can use up a fixed window, so wait for the data group's save after it. */
static int tick_checkpoint(rr_server_t *srv, uint64_t ms)
{
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(tick_for(srv, ms) == 0);
	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (rr_server_checkpoint_index(srv, RR_GROUP_DEFAULT_ID) !=
	           rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID) ||
	       rr_server_snapshot_index(srv, RR_GROUP_DEFAULT_ID) !=
	           rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID)) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < rrt_ms(5000) * 1000u);
	}

	CHECK(rr_server_is_leader(srv, RR_GROUP_DEFAULT_ID));
	return 0;
}

/* Tick until the flusher has deleted log files and the node has taken the new floor. */
static int run_floor(rr_server_t *srv)
{
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (rr_server_log_floor(srv, RR_GROUP_DEFAULT_ID) <= 1) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < rrt_ms(5000) * 1000u);
	}

	return 0;
}

static int test_compaction(uint64_t retain, int expect_delete)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	uint64_t index = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	cfg.global.txlog_file_bytes = 4096;
	cfg.global.checkpoint_interval_ms = 50;
	cfg.global.txlog_retain_bytes = retain;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK && default_ready(srv) == 0);

	for (int round = 0; round < 6; round++) {
		CHECK(commit_n(srv, 1 + (uint64_t) round * 50, 50, &index) == 0);
		CHECK(run_to(srv, index) == 0);
	}

	CHECK(tick_checkpoint(srv, 400) == 0);
	CHECK(rr_server_checkpoint_index(srv, RR_GROUP_DEFAULT_ID) == index);

	if (expect_delete) {
		CHECK(run_floor(srv) == 0);
	}

	logfiles_t after = log_files();

	if (expect_delete) {
		CHECK(after.first > 1 &&
		      after.first <= rr_server_checkpoint_index(srv, RR_GROUP_DEFAULT_ID));
		CHECK(rr_server_log_floor(srv, RR_GROUP_DEFAULT_ID) == after.first);
	} else {
		CHECK(after.count >= 5 && after.first == 1);
		CHECK(rr_server_log_floor(srv, RR_GROUP_DEFAULT_ID) == 1);
	}

	CHECK(rr_server_snapshot_index(srv, RR_GROUP_DEFAULT_ID) ==
	      rr_server_checkpoint_index(srv, RR_GROUP_DEFAULT_ID));

	rr_server_destroy(srv);

	/* The restart replays from the checkpoint, with the old files gone. */
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID) == index + 1);
	CHECK(rr_server_log_floor(srv, RR_GROUP_DEFAULT_ID) == after.first);
	CHECK(commit_n(srv, 1000, 3, &index) == 0 && run_to(srv, index) == 0);
	rr_server_destroy(srv);
	return 0;
}

typedef struct runner {
	rr_server_t *srv;
	rr_status_t st;
} runner_t;

static void *run_main(void *arg)
{
	runner_t *r = arg;

	r->st = rr_server_run(r->srv);
	return NULL;
}

/* rr_server_run ticks on its own thread until another thread stops it. */
#define CONF ROOT "/rr.conf"
#define NEEDLES 6

static const char *const g_needles[NEEDLES] = {
    "[logging] level changed from 'warn' to 'info'",
    "[topic_defaults] partitions changed from '2' to '3'",
    "needs a restart",
    "reload done: 2 setting(s) applied, 1 need a restart",
    "reload failed, the running settings are unchanged",
    "[nope]"};
static int g_seen[NEEDLES];

static void needle_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];

	(void) ctx;
	(void) level;
	memcpy(buf, line, len);
	buf[len] = '\0';

	for (int i = 0; i < NEEDLES; i++) {
		if (strstr(buf, g_needles[i]) != NULL) {
			g_seen[i]++;
		}
	}
}

static int write_conf(const char *text)
{
	rr_file_t f;

	rr_file_unlink(CONF);
	CHECK(rr_file_open(CONF, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, text, strlen(text), 0) == RR_OK);
	rr_file_close(&f);
	return 0;
}

static const char *const CONF_HEAD =
    "[server]\ntls_cert = c\ntls_key = k\ntls_ca = a\n[security]\n"
    "kek_path = kek.bin\n"
    "file_encryption_enabled = false\n[topic_defaults]\nencryption = false\npartitions = ";

/* SIGHUP in the server: live settings change, a restart-only one is reported, a bad file is not. */
static int test_reload(void)
{
	static rr_config_t cfg;
	char err[256];
	char text[512];
	rr_server_t *srv = NULL;
	uint32_t id = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	snprintf(text, sizeof(text), "%s2\n[logging]\nlevel = warn\n", CONF_HEAD);
	CHECK(write_conf(text) == 0);
	rr_config_defaults(&cfg);
	CHECK(rr_config_load(&cfg, ROOT, CONF, err, sizeof(err)) == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	cfg.global.txlog_file_bytes = 4ull << 20;
	rr_log_set_level(RR_LOG_WARN);
	rr_log_set_sink(needle_sink, NULL);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(create_topic(srv, "orders", 0, &id) == 0 && id == 1);

	/* Reload 1: the level and the partition default change, the file size needs a restart. */
	snprintf(text, sizeof(text), "%s3\n[logging]\nlevel = info\n", CONF_HEAD);
	CHECK(write_conf(text) == 0);
	rr_server_request_reload(srv);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_log_get_level() == RR_LOG_INFO);
	CHECK(g_seen[0] == 1 && g_seen[1] == 1 && g_seen[2] >= 1 && g_seen[3] == 1);
	CHECK(create_topic(srv, "payments", 0, &id) == 0 && id == 2);

	/* Reload 2: a bad file changes nothing. */
	CHECK(write_conf("[nope]\nx = 1\n") == 0);
	rr_server_request_reload(srv);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(g_seen[4] == 1);
	CHECK(rr_log_get_level() == RR_LOG_INFO);
	CHECK(create_topic(srv, "audit", 0, &id) == 0 && id == 3);

	rr_server_destroy(srv);
	rr_log_set_sink(NULL, NULL);
	rr_log_set_level(RR_LOG_ERROR);
	CHECK(check_partitions(1, 2) == 0 && check_partitions(2, 3) == 0 &&
	      check_partitions(3, 3) == 0);
	return 0;
}

/* Counts of the log lines with the text g_line_needle. */
static const char *g_line_needle;
static int g_line_seen;

static void line_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];

	(void) ctx;
	(void) level;
	memcpy(buf, line, len);
	buf[len] = '\0';

	if (strstr(buf, g_line_needle) != NULL) {
		g_line_seen++;
	}
}

static int lines_after_reload(rr_server_t *srv, const char *needle)
{
	g_line_needle = needle;
	g_line_seen = 0;
	rr_log_set_sink(line_sink, NULL);
	rr_server_request_reload(srv);

	if (tick_for(srv, 100) != 0) {
		g_line_seen = -1;
	}

	rr_log_set_sink(NULL, NULL);
	return g_line_seen;
}

static int topic_is(uint32_t topic_id, uint32_t partitions, bool encrypted)
{
	rr_meta_t m;
	rr_topic_def_t def;

	CHECK(rr_meta_load(GROUP_DIR, 1, &m) == RR_OK);
	CHECK(rr_meta_topic_def(rr_meta_find_topic(&m, topic_id), &def));
	CHECK(def.partition_count == partitions && def.encrypted == encrypted);
	rr_meta_free(&m);
	return 0;
}

/* The line of a reload of an unchanged file: the tests run with a smaller log file than it has. */
#define UNCHANGED "reload done: 0 setting(s) applied, 1 need a restart, 0 failed"

#define CONF_ENC                                                                                   \
	"[server]\ntls_cert = c\ntls_key = k\ntls_ca = a\n[logging]\nlevel = info\n[security]\n"       \
	"kek_path = kek.bin\nfile_encryption_enabled = %s\n[topic_defaults]\npartitions = %d\n%s"

/*
 * A reload cannot turn the encryption default on while the node runs without a key: the default
 * stays, the other defaults of the same file apply, and a default create keeps working.
 */
static int test_reload_encryption_no_key(void)
{
	static rr_config_t cfg;
	char err[256];
	char text[512];
	rr_server_t *srv = NULL;
	uint32_t id = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	snprintf(text, sizeof(text), CONF_ENC, "false", 2, "");
	CHECK(write_conf(text) == 0);
	rr_config_defaults(&cfg);
	CHECK(rr_config_load(&cfg, ROOT, CONF, err, sizeof(err)) == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	cfg.global.txlog_file_bytes = 4ull << 20;
	rr_log_set_level(RR_LOG_INFO);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);

	/* The file leaves the default out: it follows file_encryption_enabled. */
	snprintf(text, sizeof(text), CONF_ENC, "true", 3, "");
	CHECK(write_conf(text) == 0);
	CHECK(lines_after_reload(srv, "encryption = true needs file_encryption_enabled, which needs "
	                              "a restart: the running value stays "
	                              "(file_encryption_enabled = false)") == 1);
	CHECK(create_topic(srv, "orders", 0, &id) == 0 && id == 1);

	/* The same file again: partitions is applied by now, the two encryption settings still wait. */
	CHECK(lines_after_reload(srv, "reload done: 0 setting(s) applied, 3 need a restart, 0 "
	                              "failed") == 1);
	CHECK(lines_after_reload(srv, "encryption = true needs file_encryption_enabled") == 1);
	CHECK(create_topic(srv, "payments", 0, &id) == 0 && id == 2);

	/* The default written out in the file is held back the same way. */
	snprintf(text, sizeof(text), CONF_ENC, "true", 4, "encryption = true\n");
	CHECK(write_conf(text) == 0);
	CHECK(lines_after_reload(srv, "reload done: 1 setting(s) applied, 3 need a restart, 0 "
	                              "failed") == 1);
	CHECK(create_topic(srv, "audit", 0, &id) == 0 && id == 3);

	rr_server_destroy(srv);
	rr_log_set_level(RR_LOG_ERROR);
	CHECK(topic_is(1, 3, false) == 0 && topic_is(2, 3, false) == 0 && topic_is(3, 4, false) == 0);
	return 0;
}

/* On a node that runs with a key, a reload turns the encryption default on and off. */
static int test_reload_encryption_with_key(void)
{
	static rr_config_t cfg;
	char err[256];
	char text[512];
	rr_server_t *srv = NULL;
	uint32_t id = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	CHECK(rr_crypto_create_kek(KEK) == RR_OK);
	snprintf(text, sizeof(text), CONF_ENC, "true", 2, "encryption = false\n");
	CHECK(write_conf(text) == 0);
	rr_config_defaults(&cfg);
	CHECK(rr_config_load(&cfg, ROOT, CONF, err, sizeof(err)) == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	cfg.global.txlog_file_bytes = 4ull << 20;
	rr_log_set_level(RR_LOG_INFO);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(create_topic(srv, "orders", 0, &id) == 0 && id == 1);

	snprintf(text, sizeof(text), CONF_ENC, "true", 2, "encryption = true\n");
	CHECK(write_conf(text) == 0);
	CHECK(lines_after_reload(srv, "[topic_defaults] encryption changed from 'false' to "
	                              "'true'") == 1);
	CHECK(create_topic(srv, "payments", 0, &id) == 0 && id == 2);

	snprintf(text, sizeof(text), CONF_ENC, "true", 2, "encryption = false\n");
	CHECK(write_conf(text) == 0);
	CHECK(lines_after_reload(srv, "[topic_defaults] encryption changed from 'true' to "
	                              "'false'") == 1);
	CHECK(create_topic(srv, "audit", 0, &id) == 0 && id == 3);

	rr_server_destroy(srv);
	rr_log_set_level(RR_LOG_ERROR);
	CHECK(topic_is(1, 2, false) == 0 && topic_is(2, 2, true) == 0 && topic_is(3, 2, false) == 0);
	return 0;
}

/* Counts of the log lines that a reload of the extension list writes. */
#define EXT_NEEDLES 4

static const char *const g_ext_needles[EXT_NEEDLES] = {
    "extension test_leader loaded", "[extensions] extension changed", "is no longer listed",
    "cannot load the extension"};
static int g_ext_seen[EXT_NEEDLES];

static void ext_needle_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];

	(void) ctx;
	(void) level;
	memcpy(buf, line, len);
	buf[len] = '\0';

	for (int i = 0; i < EXT_NEEDLES; i++) {
		if (strstr(buf, g_ext_needles[i]) != NULL) {
			g_ext_seen[i]++;
		}
	}
}

static int hook_count(const rr_dl_t *dl, int which)
{
	rr_dl_fn_t fn = NULL;

	if (rr_dl_sym(dl, "rr_test_ext_hook_count", &fn) != RR_OK) {
		return -1000;
	}

	return ((int (*)(int)) fn)(which);
}

/* A reload loads a listed extension, keeps one that is no longer listed, and refuses a bad file. */
static int test_reload_extensions(void)
{
	static rr_config_t cfg;
	char err[256];
	char text[1024];
	rr_server_t *srv = NULL;
	rr_ext_manager_t *ext = NULL;
	rr_ext_roll_event_t ro = {0};
	rr_dl_t dl;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	snprintf(text, sizeof(text), "%s2\n[logging]\nlevel = info\n", CONF_HEAD);
	CHECK(write_conf(text) == 0);
	rr_config_defaults(&cfg);
	CHECK(rr_config_load(&cfg, ROOT, CONF, err, sizeof(err)) == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	cfg.global.txlog_file_bytes = 4ull << 20;
	rr_log_set_level(RR_LOG_INFO);
	rr_log_set_sink(ext_needle_sink, NULL);
	CHECK(rr_dl_open(EXT_LEADER, &dl) == RR_OK);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	rr_server_set_extensions(srv, &ext);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(!rr_hooks_active());

	/* Reload 1: the new extension loads, and its hooks run. */
	snprintf(text, sizeof(text), "%s2\n[logging]\nlevel = info\n[extensions]\nextension = %s\n",
	         CONF_HEAD, EXT_LEADER);
	CHECK(write_conf(text) == 0);
	rr_server_request_reload(srv);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(g_ext_seen[0] == 1 && g_ext_seen[1] == 1);
	CHECK(rr_hooks_active() && rr_ext_count(ext) == 1 && rr_ext_has_path(ext, EXT_LEADER));
	rr_hooks_after_roll(&ro, 0, RR_EXT_MASK_ALL);
	CHECK(hook_count(&dl, 26) == 1);

	/* Reload 2: the line is gone. The extension stays loaded and the reload only warns. */
	snprintf(text, sizeof(text), "%s2\n[logging]\nlevel = info\n", CONF_HEAD);
	CHECK(write_conf(text) == 0);
	rr_server_request_reload(srv);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(g_ext_seen[2] >= 1 && rr_ext_count(ext) == 1);

	/* Reload 3: a file that cannot load is an error, and the loaded set stays as it was. */
	snprintf(text, sizeof(text),
	         "%s2\n[logging]\nlevel = info\n[extensions]\nextension = %s\nextension = "
	         "/nonexistent/none.so\n",
	         CONF_HEAD, EXT_LEADER);
	CHECK(write_conf(text) == 0);
	rr_server_request_reload(srv);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(g_ext_seen[3] == 1 && rr_ext_count(ext) == 1 &&
	      !rr_ext_has_path(ext, "/nonexistent/none.so"));

	rr_server_destroy(srv);
	rr_ext_unload(ext);
	rr_dl_close(&dl);
	rr_log_set_sink(NULL, NULL);
	rr_log_set_level(RR_LOG_ERROR);
	return 0;
}

/* An extension line added after a list that is longer than the text of a reload log line loads. */
static int test_reload_extensions_long_list(void)
{
	static rr_config_t cfg;
	char err[256];
	char path[RR_PATH_MAX];
	char text[1536];
	rr_server_t *srv = NULL;
	rr_ext_manager_t *ext = NULL;
	rr_ext_spec_t spec = {path};
	rr_ext_settings_t none = {ROOT, NULL, 0, 0, NULL};
	size_t used = 0;

	/* The same file under a longer name: "/." in front of an absolute path changes nothing. */
	while (used + strlen(EXT_SETTINGS) < RR_CONFIG_VALUE_TEXT_MAX + 32u) {
		CHECK(used + 2u < sizeof(path));
		path[used++] = '/';
		path[used++] = '.';
	}

	CHECK(used + strlen(EXT_SETTINGS) < sizeof(path));
	memcpy(path + used, EXT_SETTINGS, strlen(EXT_SETTINGS) + 1u);

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	snprintf(text, sizeof(text), "%s2\n[logging]\nlevel = info\n[extensions]\nextension = %s\n",
	         CONF_HEAD, path);
	CHECK(write_conf(text) == 0);
	rr_config_defaults(&cfg);
	CHECK(rr_config_load(&cfg, ROOT, CONF, err, sizeof(err)) == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	cfg.global.txlog_file_bytes = 4ull << 20;
	rr_log_set_level(RR_LOG_INFO);
	CHECK(rr_ext_load(&spec, 1, &none, &ext) == RR_OK && ext != NULL);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	rr_server_set_extensions(srv, &ext);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_ext_count(ext) == 1 && rr_ext_has_path(ext, path));

	snprintf(text, sizeof(text),
	         "%s2\n[logging]\nlevel = info\n[extensions]\nextension = %s\nextension = %s\n",
	         CONF_HEAD, path, EXT_LEADER);
	CHECK(write_conf(text) == 0);
	CHECK(lines_after_reload(srv, "extension test_leader loaded") == 1);
	CHECK(rr_ext_count(ext) == 2 && rr_ext_has_path(ext, EXT_LEADER));

	/* The same file again is no change. */
	CHECK(lines_after_reload(srv, UNCHANGED) == 1);
	CHECK(rr_ext_count(ext) == 2);

	rr_server_destroy(srv);
	rr_ext_unload(ext);
	rr_log_set_level(RR_LOG_ERROR);
	return 0;
}

static uint64_t ext_num(const rr_dl_t *dl, const char *name, int idx)
{
	rr_dl_fn_t fn = NULL;

	if (rr_dl_sym(dl, name, &fn) != RR_OK) {
		return 999999;
	}

	return ((uint64_t (*)(int)) fn)(idx);
}

static int write_ext_conf(const char *ext_lines)
{
	char text[1024];

	snprintf(text, sizeof(text), "%s2\n[logging]\nlevel = info\n[extensions]\nextension = %s\n%s",
	         CONF_HEAD, EXT_SETTINGS, ext_lines);
	return write_conf(text);
}

/* A reload applies live [ext.<name>] items per extension, all or nothing. */
static int test_reload_ext_settings(void)
{
	static rr_config_t cfg;
	char err[256];
	rr_server_t *srv = NULL;
	rr_ext_manager_t *ext = NULL;
	rr_dl_t dl;
	rr_ext_spec_t spec = {EXT_SETTINGS};
	rr_ext_settings_t none = {ROOT, NULL, 0, 0, NULL};

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	CHECK(write_ext_conf("") == 0);
	rr_config_defaults(&cfg);
	CHECK(rr_config_load(&cfg, ROOT, CONF, err, sizeof(err)) == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	cfg.global.txlog_file_bytes = 4ull << 20;
	rr_log_set_level(RR_LOG_INFO);
	CHECK(rr_dl_open(EXT_SETTINGS, &dl) == RR_OK);
	CHECK(rr_ext_load(&spec, 1, &none, &ext) == RR_OK && ext != NULL);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	rr_server_set_extensions(srv, &ext);
	CHECK(tick_for(srv, 100) == 0);

	CHECK(rr_ext_count(ext) == 1 && ext_num(&dl, "rr_test_ext_live_read", 0) == 5);

	CHECK(write_ext_conf("[ext.test_settings]\nlcount = 50\nlmode = full\n") == 0);
	rr_server_request_reload(srv);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(ext_num(&dl, "rr_test_ext_live_read", 0) == 50 &&
	      ext_num(&dl, "rr_test_ext_live_read", 1) == 'f');
	CHECK(ext_num(&dl, "rr_test_ext_sc", 0) == 1 && ext_num(&dl, "rr_test_ext_sc", 2) == 2);

	/* One bad value rejects every live value of that extension. */
	CHECK(write_ext_conf("[ext.test_settings]\nlcount = 500\nlmode = off\n") == 0);
	rr_server_request_reload(srv);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(ext_num(&dl, "rr_test_ext_live_read", 0) == 50 &&
	      ext_num(&dl, "rr_test_ext_live_read", 1) == 'f' &&
	      ext_num(&dl, "rr_test_ext_sc", 0) == 1);

	/* A restart-only item next to a live one: the live one applies, the other keeps its value. */
	CHECK(write_ext_conf("[ext.test_settings]\nlcount = 60\nlmode = full\ncount = 9\n") == 0);
	rr_server_request_reload(srv);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(ext_num(&dl, "rr_test_ext_live_read", 0) == 60 &&
	      ext_num(&dl, "rr_test_ext_num", 0) == 5 && ext_num(&dl, "rr_test_ext_sc", 0) == 2);

	rr_server_destroy(srv);
	rr_ext_unload(ext);
	rr_dl_close(&dl);
	rr_log_set_level(RR_LOG_ERROR);
	return 0;
}

/* A live [ext.<name>] item set back to its value of the start goes back in the extension too. */
static int test_reload_ext_setting_back(void)
{
	static rr_config_t cfg;
	char err[256];
	rr_server_t *srv = NULL;
	rr_ext_manager_t *ext = NULL;
	rr_dl_t dl;
	rr_ext_spec_t spec = {EXT_SETTINGS};
	rr_ext_item_t item = {"lcount", "10", 1};
	rr_ext_section_t section = {"test_settings", 1, &item, 1};
	rr_ext_settings_t settings = {ROOT, &section, 1, 0, NULL};

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	CHECK(write_ext_conf("[ext.test_settings]\nlcount = 10\n") == 0);
	rr_config_defaults(&cfg);
	CHECK(rr_config_load(&cfg, ROOT, CONF, err, sizeof(err)) == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	cfg.global.txlog_file_bytes = 4ull << 20;
	rr_log_set_level(RR_LOG_INFO);
	CHECK(rr_dl_open(EXT_SETTINGS, &dl) == RR_OK);
	CHECK(rr_ext_load(&spec, 1, &settings, &ext) == RR_OK && ext != NULL);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	rr_server_set_extensions(srv, &ext);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(ext_num(&dl, "rr_test_ext_live_read", 0) == 10);

	uint64_t calls = ext_num(&dl, "rr_test_ext_sc", 0);

	CHECK(write_ext_conf("[ext.test_settings]\nlcount = 20\n") == 0);
	rr_server_request_reload(srv);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(ext_num(&dl, "rr_test_ext_live_read", 0) == 20 &&
	      ext_num(&dl, "rr_test_ext_sc", 0) == calls + 1u);

	/* The same file again, as a log rotation does. */
	rr_server_request_reload(srv);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(ext_num(&dl, "rr_test_ext_live_read", 0) == 20);

	uint64_t repeated = ext_num(&dl, "rr_test_ext_sc", 0) - calls - 1u;

	CHECK(write_ext_conf("[ext.test_settings]\nlcount = 10\n") == 0);
	rr_server_request_reload(srv);
	CHECK(tick_for(srv, 100) == 0);

	uint64_t back = ext_num(&dl, "rr_test_ext_live_read", 0);

	if (back != 10 || repeated != 0) {
		fprintf(stderr,
		        "lcount = 10 in the file, %llu in the extension; %llu hook calls for a reload of "
		        "an unchanged file\n",
		        (unsigned long long) back, (unsigned long long) repeated);
	}

	CHECK(back == 10);
	CHECK(repeated == 0);

	rr_server_destroy(srv);
	rr_ext_unload(ext);
	rr_dl_close(&dl);
	rr_log_set_level(RR_LOG_ERROR);
	return 0;
}

/*
 * An applied live [ext.<name>] item is the running value: the same file again calls no hook, the
 * hook gets the value it had as the old one, and a refused change leaves the running value.
 */
static int test_reload_ext_setting_kept(void)
{
	static rr_config_t cfg;
	char err[256];
	rr_server_t *srv = NULL;
	rr_ext_manager_t *ext = NULL;
	rr_dl_t dl;
	rr_dl_fn_t fn = NULL;
	rr_ext_spec_t spec = {EXT_SETTINGS};
	rr_ext_settings_t none = {ROOT, NULL, 0, 0, NULL};

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	CHECK(write_ext_conf("") == 0);
	rr_config_defaults(&cfg);
	CHECK(rr_config_load(&cfg, ROOT, CONF, err, sizeof(err)) == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	cfg.global.txlog_file_bytes = 4ull << 20;
	rr_log_set_level(RR_LOG_INFO);
	CHECK(rr_dl_open(EXT_SETTINGS, &dl) == RR_OK);
	CHECK(rr_dl_sym(&dl, "rr_test_ext_sc_result", &fn) == RR_OK);
	CHECK(rr_ext_load(&spec, 1, &none, &ext) == RR_OK && ext != NULL);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	rr_server_set_extensions(srv, &ext);
	CHECK(tick_for(srv, 100) == 0);

	uint64_t calls = ext_num(&dl, "rr_test_ext_sc", 0);

	/* The file gets the section: the item is new in the running config. */
	CHECK(write_ext_conf("[ext.test_settings]\nlcount = 20\n") == 0);
	CHECK(lines_after_reload(srv, "[ext.test_settings] lcount changed") == 1);
	CHECK(ext_num(&dl, "rr_test_ext_live_read", 0) == 20 &&
	      ext_num(&dl, "rr_test_ext_sc", 0) == calls + 1u);
	CHECK(lines_after_reload(srv, UNCHANGED) == 1);
	CHECK(ext_num(&dl, "rr_test_ext_sc", 0) == calls + 1u);

	/* A second item of the section is added next to the one that is kept. */
	CHECK(write_ext_conf("[ext.test_settings]\nlcount = 20\nlmode = full\n") == 0);
	CHECK(lines_after_reload(srv, "[ext.test_settings] lmode changed") == 1);
	CHECK(ext_num(&dl, "rr_test_ext_sc", 0) == calls + 2u &&
	      ext_num(&dl, "rr_test_ext_sc", 2) == 1);
	CHECK(lines_after_reload(srv, UNCHANGED) == 1);

	/* A value out of range is refused on every reload and is never the running value. */
	CHECK(write_ext_conf("[ext.test_settings]\nlcount = 500\nlmode = full\n") == 0);
	CHECK(lines_after_reload(srv, "reload done: 0 setting(s) applied, 1 need a restart, 1 "
	                              "failed") == 1);
	CHECK(lines_after_reload(srv, "reload done: 0 setting(s) applied, 1 need a restart, 1 "
	                              "failed") == 1);
	CHECK(ext_num(&dl, "rr_test_ext_live_read", 0) == 20 &&
	      ext_num(&dl, "rr_test_ext_sc", 0) == calls + 2u);

	/* A valid value after it is applied once, and the hook gets 20 as the old value. */
	CHECK(write_ext_conf("[ext.test_settings]\nlcount = 30\nlmode = full\n") == 0);
	CHECK(lines_after_reload(srv, "[ext.test_settings] lcount changed") == 1);
	CHECK(ext_num(&dl, "rr_test_ext_live_read", 0) == 30 &&
	      ext_num(&dl, "rr_test_ext_sc", 0) == calls + 3u &&
	      ext_num(&dl, "rr_test_ext_sc", 4) == 20);
	CHECK(lines_after_reload(srv, UNCHANGED) == 1);
	CHECK(ext_num(&dl, "rr_test_ext_sc", 0) == calls + 3u);

	/* The hook refuses 40: the running value stays 30, so the next reload offers 40 again. */
	((void (*)(int)) fn)(1);
	CHECK(write_ext_conf("[ext.test_settings]\nlcount = 40\nlmode = full\n") == 0);
	CHECK(lines_after_reload(srv, "lcount not applied, the old value stays") == 1);
	CHECK(ext_num(&dl, "rr_test_ext_live_read", 0) == 30 &&
	      ext_num(&dl, "rr_test_ext_sc", 0) == calls + 4u);
	((void (*)(int)) fn)(0);
	CHECK(lines_after_reload(srv, "[ext.test_settings] lcount changed") == 1);
	CHECK(ext_num(&dl, "rr_test_ext_live_read", 0) == 40 &&
	      ext_num(&dl, "rr_test_ext_sc", 0) == calls + 5u &&
	      ext_num(&dl, "rr_test_ext_sc", 4) == 30);

	/* An item that leaves the file keeps its running value and is reported on every reload. */
	CHECK(write_ext_conf("[ext.test_settings]\nlmode = full\n") == 0);
	CHECK(lines_after_reload(srv, "[ext.test_settings] lcount changed from '40' to '': needs a "
	                              "restart") == 1);
	CHECK(lines_after_reload(srv, "[ext.test_settings] lcount changed from '40' to '': needs a "
	                              "restart") == 1);
	CHECK(ext_num(&dl, "rr_test_ext_live_read", 0) == 40 &&
	      ext_num(&dl, "rr_test_ext_sc", 0) == calls + 5u);

	rr_server_destroy(srv);
	rr_ext_unload(ext);
	rr_dl_close(&dl);
	rr_log_set_level(RR_LOG_ERROR);
	return 0;
}

/*
 * A live item is not applied when the running config cannot keep it: every section is taken by
 * another name, or the section of the extension is full of other items.
 */
static int test_reload_ext_setting_no_room(bool full_section)
{
	static rr_config_t cfg;
	char err[256];
	char text[512];
	rr_server_t *srv = NULL;
	rr_ext_manager_t *ext = NULL;
	rr_dl_t dl;
	rr_ext_spec_t spec = {EXT_SETTINGS};
	rr_ext_settings_t none = {ROOT, NULL, 0, 0, NULL};
	size_t used = 0;

	unsigned held = full_section ? RR_EXT_ITEMS_MAX : RR_EXTENSIONS_MAX;
	char done[96];

	if (full_section) {
		used = (size_t) snprintf(text, sizeof(text), "[ext.test_settings]\n");
	}

	for (unsigned i = 0; i < held; i++) {
		int n = snprintf(text + used, sizeof(text) - used,
		                 full_section ? "k%u = 1\n" : "[ext.other%u]\nx = 1\n", i);

		CHECK(n > 0 && (size_t) n < sizeof(text) - used);
		used += (size_t) n;
	}

	snprintf(done, sizeof(done), "reload done: 0 setting(s) applied, %u need a restart, 1 failed",
	         held + 1u);

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	CHECK(write_ext_conf(text) == 0);
	rr_config_defaults(&cfg);
	CHECK(rr_config_load(&cfg, ROOT, CONF, err, sizeof(err)) == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	cfg.global.txlog_file_bytes = 4ull << 20;
	CHECK(cfg.ext_section_count == (full_section ? 1u : RR_EXTENSIONS_MAX));
	CHECK(cfg.ext_sections[0].count == (full_section ? RR_EXT_ITEMS_MAX : 1u));
	rr_log_set_level(RR_LOG_INFO);
	CHECK(rr_dl_open(EXT_SETTINGS, &dl) == RR_OK);
	CHECK(rr_ext_load(&spec, 1, &none, &ext) == RR_OK && ext != NULL);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	rr_server_set_extensions(srv, &ext);
	CHECK(tick_for(srv, 100) == 0);

	uint64_t calls = ext_num(&dl, "rr_test_ext_sc", 0);

	CHECK(write_ext_conf("[ext.test_settings]\nlcount = 20\n") == 0);
	CHECK(lines_after_reload(srv, "lcount not applied, the old value stays: the running settings "
	                              "have no room for it") == 1);
	CHECK(lines_after_reload(srv, done) == 1);
	CHECK(ext_num(&dl, "rr_test_ext_live_read", 0) == 5 &&
	      ext_num(&dl, "rr_test_ext_sc", 0) == calls);

	rr_server_destroy(srv);
	rr_ext_unload(ext);
	rr_dl_close(&dl);
	rr_log_set_level(RR_LOG_ERROR);
	return 0;
}

static int ext_state(rr_server_t *srv, const char *topic, uint32_t *version, uint32_t *count)
{
	rr_server_ext_spec_t spec = {0};
	rr_server_ext_impact_t im;

	spec.name = topic;
	spec.expected_version = *version;
	CHECK(rr_server_topic_ext_impact(srv, &spec, &im) == RR_OK);
	*version = im.ext_version;
	*count = im.count;
	return 0;
}

/* Create with an extension is atomic, enable and disable change the set and the blob file. */
static int test_topic_ext(void)
{
	static rr_config_t cfg;
	char err[256];
	char text[1024];
	rr_server_t *srv = NULL;
	rr_ext_manager_t *ext = NULL;
	rr_server_topic_spec_t ts = {0};
	rr_server_ext_spec_t es = {0};
	rr_server_ext_impact_t im;
	uint32_t id = 0;
	uint32_t other = 0;
	uint64_t other_index = 0;
	uint32_t version = 0;
	uint32_t count = 0;
	uint64_t index = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	snprintf(text, sizeof(text), "%s2\n[logging]\nlevel = error\n", CONF_HEAD);
	CHECK(write_conf(text) == 0);
	rr_config_defaults(&cfg);
	CHECK(rr_config_load(&cfg, ROOT, CONF, err, sizeof(err)) == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	cfg.global.txlog_file_bytes = 4ull << 20;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	rr_server_set_extensions(srv, &ext);
	snprintf(text, sizeof(text), "%s2\n[logging]\nlevel = error\n[extensions]\nextension = %s\n",
	         CONF_HEAD, EXT_LEADER);
	CHECK(write_conf(text) == 0);
	rr_server_request_reload(srv);
	CHECK(tick_for(srv, 100) == 0 && rr_ext_count(ext) == 1);

	/* An extension that is not loaded stops the create: the topic does not exist. */
	ts.name = "orders";
	ts.extensions[0] = "nope";
	ts.extension_count = 1;
	CHECK(rr_server_topic_create(srv, &ts, &id, &index) == RR_ERR_EXT_MISSING);
	ts.extensions[0] = "Bad Name";
	CHECK(rr_server_topic_create(srv, &ts, &id, &index) == RR_ERR_INVALID);
	CHECK(rr_server_topic_find(srv, "orders", &other) == RR_ERR_NOT_FOUND);

	ts.extensions[0] = "test_leader";
	CHECK(rr_server_topic_create(srv, &ts, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);
	version = 1;
	CHECK(ext_state(srv, "orders", &version, &count) == 0 && version == 1 && count == 1);

	/* Guards: another version, a missing extension, a name in both lists, an unknown topic. */
	es.name = "orders";
	es.expected_version = 7;
	es.disable[0] = "test_leader";
	es.disable_count = 1;
	CHECK(rr_server_topic_ext(srv, &es, &index) == RR_ERR_CONFLICT);
	es.expected_version = 1;
	es.disable[0] = "other";
	CHECK(rr_server_topic_ext(srv, &es, &index) == RR_ERR_NOT_FOUND);
	es.disable_count = 0;
	es.enable[0] = "nope";
	es.enable_count = 1;
	CHECK(rr_server_topic_ext(srv, &es, &index) == RR_ERR_EXT_MISSING);
	es.enable[0] = "test_leader";
	es.disable[0] = "test_leader";
	es.disable_count = 1;
	CHECK(rr_server_topic_ext(srv, &es, &index) == RR_ERR_INVALID);
	es.disable_count = 0;
	es.name = "unknown";
	CHECK(rr_server_topic_ext(srv, &es, &index) == RR_ERR_NOT_FOUND);
	es.name = "orders";

	/* Enabling what is already enabled changes nothing. */
	CHECK(rr_server_topic_ext(srv, &es, &index) == RR_OK && index == 0);

	/* Disable: one change in flight blocks the next until it is applied. */
	es.enable_count = 0;
	es.disable[0] = "test_leader";
	es.disable_count = 1;
	CHECK(rr_server_topic_ext_impact(srv, &es, &im) == RR_OK && im.removed == 1 && im.count == 0);
	CHECK(rr_server_topic_ext(srv, &es, &index) == RR_OK && index != 0);
	CHECK(rr_server_topic_ext(srv, &es, &other_index) == RR_ERR_TIMEOUT);
	CHECK(run_topic(srv, index, id) == 0);
	version = 2;
	CHECK(ext_state(srv, "orders", &version, &count) == 0 && version == 2 && count == 0);
	CHECK(!file_exists(ROOT "/groups/1/extensions/test_leader/topics/1/state.ext"));

	/* Enable again: version 3, the blob file is written. */
	es.disable_count = 0;
	es.enable[0] = "test_leader";
	es.enable_count = 1;
	es.expected_version = 2;
	CHECK(rr_server_topic_ext(srv, &es, &index) == RR_OK && index != 0);
	CHECK(run_topic(srv, index, id) == 0);
	version = 3;
	CHECK(ext_state(srv, "orders", &version, &count) == 0 && version == 3 && count == 1);
	CHECK(file_exists(ROOT "/groups/1/extensions/test_leader/topics/1/state.ext"));

	/* Disabling deletes the blob file. */
	es.enable_count = 0;
	es.disable[0] = "test_leader";
	es.disable_count = 1;
	es.expected_version = 3;
	CHECK(rr_server_topic_ext(srv, &es, &index) == RR_OK && index != 0);
	CHECK(run_topic(srv, index, id) == 0);
	CHECK(!file_exists(ROOT "/groups/1/extensions/test_leader/topics/1/state.ext"));

	/* The set and the version survive a restart. */
	rr_server_destroy(srv);
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	version = 4;
	CHECK(ext_state(srv, "orders", &version, &count) == 0 && version == 4 && count == 0);
	rr_server_destroy(srv);
	rr_ext_unload(ext);
	return 0;
}

/* A restart from a checkpoint tells a loaded extension the blob of each topic that enables it. */
static int test_ext_restore(void)
{
	static rr_config_t cfg;
	char err[256];
	char text[1024];
	rr_server_t *srv = NULL;
	rr_ext_manager_t *ext = NULL;
	rr_ext_spec_t spec = {EXT_LEADER};
	rr_ext_settings_t none = {ROOT, NULL, 0, 0, NULL};
	rr_server_topic_spec_t ts = {0};
	rr_dl_t dl;
	uint32_t id = 0;
	uint64_t index = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	snprintf(text, sizeof(text), "%s2\n[logging]\nlevel = error\n[extensions]\nextension = %s\n",
	         CONF_HEAD, EXT_LEADER);
	CHECK(write_conf(text) == 0);
	rr_config_defaults(&cfg);
	CHECK(rr_config_load(&cfg, ROOT, CONF, err, sizeof(err)) == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	cfg.global.txlog_file_bytes = 4ull << 20;
	CHECK(rr_dl_open(EXT_LEADER, &dl) == RR_OK);
	CHECK(rr_ext_load(&spec, 1, &none, &ext) == RR_OK && ext != NULL);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	rr_server_set_extensions(srv, &ext);

	ts.name = "orders";
	ts.extensions[0] = "test_leader";
	ts.extension_count = 1;
	CHECK(rr_server_topic_create(srv, &ts, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);
	rr_server_destroy(srv);
	rr_ext_unload(ext);
	ext = NULL;

	/* The clean stop saved a checkpoint: only the restore tells the extension. */
	const int base = hook_count(&dl, 34);

	CHECK(rr_ext_load(&spec, 1, &none, &ext) == RR_OK && ext != NULL);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	rr_server_set_extensions(srv, &ext);
	CHECK(hook_count(&dl, 34) == base + 1);
	CHECK(hook_count(&dl, 35) == 6 && hook_count(&dl, 37) == 1);
	rr_server_destroy(srv);
	rr_ext_unload(ext);
	rr_dl_close(&dl);
	return 0;
}

/* A node that restarts without an enabled extension is unhealthy until the extension loads. */
static int test_ext_missing(void)
{
	static rr_config_t cfg;
	char err[256];
	char text[1024];
	rr_server_t *srv = NULL;
	rr_ext_manager_t *ext = NULL;
	rr_server_topic_spec_t ts = {0};
	uint32_t id = 0;
	uint64_t index = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	snprintf(text, sizeof(text), "%s2\n[logging]\nlevel = error\n", CONF_HEAD);
	CHECK(write_conf(text) == 0);
	rr_config_defaults(&cfg);
	CHECK(rr_config_load(&cfg, ROOT, CONF, err, sizeof(err)) == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	cfg.global.txlog_file_bytes = 4ull << 20;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	rr_server_set_extensions(srv, &ext);
	snprintf(text, sizeof(text), "%s2\n[logging]\nlevel = error\n[extensions]\nextension = %s\n",
	         CONF_HEAD, EXT_LEADER);
	CHECK(write_conf(text) == 0);
	rr_server_request_reload(srv);
	CHECK(tick_for(srv, 100) == 0 && rr_ext_count(ext) == 1);
	CHECK(rr_server_ext_health(srv) == RR_SERVER_EXT_OK);

	ts.name = "orders";
	ts.extensions[0] = "test_leader";
	ts.extension_count = 1;
	CHECK(rr_server_topic_create(srv, &ts, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);
	CHECK(rr_server_ext_health(srv) == RR_SERVER_EXT_OK);
	rr_server_destroy(srv);
	rr_ext_unload(ext);
	ext = NULL;

	/* The restart replays the create with no extension loaded. */
	snprintf(text, sizeof(text), "%s2\n[logging]\nlevel = error\n", CONF_HEAD);
	CHECK(write_conf(text) == 0);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	rr_server_set_extensions(srv, &ext);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_ext_health(srv) == RR_SERVER_EXT_STOPPED);

	/* The apply is stopped: a new entry commits but is not applied. */
	CHECK(commit_n(srv, 1, 1, &index) == 0);
	CHECK(tick_for(srv, 300) == 0);
	CHECK(rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID) < index);

	/* A reload that loads the extension makes the node healthy again, and the apply goes on. */
	snprintf(text, sizeof(text), "%s2\n[logging]\nlevel = error\n[extensions]\nextension = %s\n",
	         CONF_HEAD, EXT_LEADER);
	CHECK(write_conf(text) == 0);
	rr_server_request_reload(srv);
	CHECK(tick_for(srv, 100) == 0 && rr_ext_count(ext) == 1);
	CHECK(rr_server_ext_health(srv) == RR_SERVER_EXT_OK);
	CHECK(run_to(srv, index) == 0);
	rr_server_destroy(srv);
	rr_ext_unload(ext);
	return 0;
}

static int group_gone(unsigned id)
{
	static const char *const base[3] = {TXLOG, TOPICS, ROOT "/groups"};
	rr_path_kind_t kind;
	char path[128];

	for (int i = 0; i < 3; i++) {
		snprintf(path, sizeof(path), "%s/%u", base[i], id);

		if (rr_path_kind(path, &kind) != RR_ERR_NOT_FOUND) {
			return 0;
		}
	}

	return 1;
}

/* The last drop of a group deletes it with its files, also when the node could not run it. */
static int test_group_delete(void)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	rr_ext_manager_t *ext = NULL;
	rr_ext_spec_t spec = {EXT_LEADER};
	rr_ext_settings_t none = {ROOT, NULL, 0, 0, NULL};
	rr_server_topic_spec_t bills = {.name = "bills",
	                                .extensions = {"test_leader"},
	                                .extension_count = 1,
	                                .group = "billing",
	                                .create_group = true};
	rr_server_topic_spec_t more = {.name = "refunds", .group = "billing"};
	rr_path_kind_t kind;
	rr_meta_t m;
	rr_dl_t dl;
	uint32_t id = 0;
	uint32_t id2 = 0;
	uint64_t index = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	CHECK(rr_dl_open(EXT_LEADER, &dl) == RR_OK);
	CHECK(rr_ext_load(&spec, 1, &none, &ext) == RR_OK && ext != NULL);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	rr_server_set_extensions(srv, &ext);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_topic_create(srv, &bills, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);
	CHECK(rr_server_topic_create(srv, &more, &id2, &index) == RR_OK);
	CHECK(run_topic(srv, index, id2) == 0);

	/* A topic is left: the group stays. */
	CHECK(rr_server_topic_drop(srv, "refunds", &index) == RR_OK);
	CHECK(run_topic(srv, index, id2) == 0 && tick_for(srv, 50) == 0);
	CHECK(!group_gone(2));
	rr_server_destroy(srv);
	rr_ext_unload(ext);
	ext = NULL;

	/* Without its extension the group is stopped. It can still be deleted: the node is healthy. */
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	rr_server_set_extensions(srv, &ext);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_ext_health(srv) != RR_SERVER_EXT_OK);
	CHECK(rr_server_topic_drop(srv, "bills", &index) == RR_OK);

	/* The group may be gone when the create applies. */
	CHECK(rr_server_topic_create(srv, &more, &id2, &index) == RR_ERR_TIMEOUT);
	CHECK(run_topic(srv, index, id) == 0);
	CHECK(group_gone(2) && rr_server_ext_health(srv) == RR_SERVER_EXT_OK);

	/* The saved table must not name the group once its files are gone. The default group stays. */
	CHECK(rr_meta_load(TXLOG "/0", 0, &m) == RR_OK);
	CHECK(m.group_count == 1 && m.groups[0].id == 1 && m.group_id_hwm == 2);
	rr_meta_free(&m);
	rr_server_destroy(srv);

	/* Only the cluster group has the table: the clean stop saved the default group's state. */
	CHECK(rr_meta_load(TXLOG "/1", 1, &m) == RR_OK && m.group_count == 0);
	rr_meta_free(&m);

	/* The name is free, the id is not. The extension hears of the drop. */
	CHECK(rr_ext_load(&spec, 1, &none, &ext) == RR_OK && ext != NULL);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	rr_server_set_extensions(srv, &ext);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_topic_create(srv, &bills, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0 && !group_gone(3));

	const int drops = hook_count(&dl, 30);

	CHECK(rr_server_topic_drop(srv, "bills", &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);
	CHECK(group_gone(3) && hook_count(&dl, 30) == drops + 1);
	rr_server_destroy(srv);
	rr_ext_unload(ext);
	ext = NULL;

	/* A start finishes a delete that was cut short. Group 9 was never handed out. */
	CHECK(rr_dir_create_all(TXLOG "/3") == RR_OK && rr_dir_create_all(TXLOG "/9") == RR_OK);
	CHECK(rr_dir_create_all(TOPICS "/3/bills/00000") == RR_OK);
	CHECK(rr_dir_create_all(ROOT "/groups/3/extensions") == RR_OK);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(group_gone(3) && rr_path_kind(TXLOG "/9", &kind) == RR_OK);
	CHECK(rr_path_kind(META, &kind) == RR_OK);
	rr_server_destroy(srv);
	rr_dl_close(&dl);
	return 0;
}

/* Group id is open on the standalone node with the node as its only voter. */
static int standalone_runs(rr_server_t *srv, uint32_t id)
{
#ifdef RR_TEST_HOOKS
	static rr_server_test_group_t tg;

	CHECK(rr_server_test_group(srv, id, &tg) == RR_OK);
	CHECK(tg.leader && tg.topics == 1 && tg.member_count == 1 && tg.members[0].voting != 0);
#else
	RR_UNUSED(srv);
	RR_UNUSED(id);
#endif
	return 0;
}

/* A standalone node runs a group that it makes, also after a restart, and drops it. */
static int test_standalone_new_group(void)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	rr_server_topic_spec_t spec = {.name = "bills", .group = "billing", .create_group = true};
	uint32_t id = 0;
	uint32_t found = 0;
	uint64_t index = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_topic_create(srv, &spec, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);
	CHECK(rr_server_topic_find(srv, "bills", &found) == RR_OK && found == id);
	CHECK(!group_gone(2) && standalone_runs(srv, 2) == 0);
	rr_server_destroy(srv);

	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_topic_find(srv, "bills", &found) == RR_OK && found == id);
	CHECK(standalone_runs(srv, 2) == 0);
	CHECK(rr_server_topic_drop(srv, "bills", &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0 && tick_for(srv, 50) == 0);
	CHECK(rr_server_topic_find(srv, "bills", &found) == RR_ERR_NOT_FOUND && group_gone(2));
	rr_server_destroy(srv);
	return 0;
}

#ifdef RR_TEST_HOOKS
/* 0 when the group is open with the node as its only voter and leader, or (out) takes no part. */
static int standalone_group(rr_server_t *srv, uint32_t id, bool out)
{
	static rr_server_test_group_t tg;

	CHECK(rr_server_test_group(srv, id, &tg) == RR_OK && tg.member_count == 1);
	CHECK(out ? !tg.leader && !tg.members[0].voting && tg.applied == 0
	          : tg.leader && tg.members[0].voting);
	return 0;
}
#endif

/*
 * A standalone node that lost the folders of a group and kept the held mark stays up and does not
 * open the group, and its other group runs. With the mark removed it starts the group empty, as
 * its only voter. The cluster group is held out instead.
 */
static int test_standalone_lost_group(void)
{
#ifdef RR_TEST_HOOKS
	static rr_server_test_group_t tg;
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	rr_server_topic_spec_t spec = {.name = "bills", .group = "billing", .create_group = true};
	rr_path_kind_t kind;
	uint32_t id = 0;
	uint64_t index = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_topic_create(srv, &spec, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);
	rr_server_destroy(srv);

	/* The first saved member list of the cluster group brings its mark. */
	CHECK(rr_path_kind(TXLOG "/0.held", &kind) == RR_OK);

	/* A start from saved member lists writes the marks. */
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	rr_server_destroy(srv);
	CHECK(rr_path_kind(TXLOG "/1.held", &kind) == RR_OK);
	CHECK(rr_path_kind(TXLOG "/2.held", &kind) == RR_OK);

	/* The default group is lost: not opened, and group 2 runs. */
	rm_dir(TXLOG "/1");
	rm_dir(TOPICS "/1");
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_test_group(srv, 1, &tg) == RR_ERR_NOT_FOUND && standalone_runs(srv, 2) == 0);
	rr_server_destroy(srv);

	/* Still lost after a clean stop. The admin accepts the loss: the group starts empty. */
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_test_group(srv, 1, &tg) == RR_ERR_NOT_FOUND);
	rr_server_destroy(srv);
	CHECK(rr_file_unlink(TXLOG "/1.held") == RR_OK);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(standalone_group(srv, 1, false) == 0 && standalone_runs(srv, 2) == 0);
	rr_server_destroy(srv);

	/* Group 2 is lost: not opened, and the default group runs. */
	rm_dir(TXLOG "/2");
	rm_dir(TOPICS "/2");
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_test_group(srv, 2, &tg) == RR_ERR_NOT_FOUND);
	CHECK(standalone_group(srv, 1, false) == 0);
	rr_server_destroy(srv);
	CHECK(rr_file_unlink(TXLOG "/2.held") == RR_OK);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(standalone_group(srv, 2, false) == 0 && standalone_group(srv, 1, false) == 0);
	rr_server_destroy(srv);

	/* The cluster group is lost: held out, and the node stays up. */
	rm_dir(TXLOG "/0");
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(standalone_group(srv, RR_GROUP_CLUSTER_ID, true) == 0);
	rr_server_destroy(srv);
#endif
	return 0;
}

#ifdef RR_TEST_HOOKS
static int g_open_failed;
static int g_open_held;

static void open_failed_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];

	RR_UNUSED(ctx);
	memcpy(buf, line, len);
	buf[len] = '\0';
	g_open_failed += level == RR_LOG_ERROR && strstr(buf, "cannot open a group") != NULL;
	g_open_held += level == RR_LOG_ERROR && strstr(buf, "held out on this node") != NULL;
}
#endif

/*
 * A group that fails to open stays closed: the node starts, the group after it opens, and it is
 * tried again after the retry wait, not at every tick.
 */
static int test_group_open_fails(void)
{
#ifdef RR_TEST_HOOKS
	static rr_server_test_group_t tg;
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	rr_server_topic_spec_t bills = {.name = "bills", .group = "billing", .create_group = true};
	rr_server_topic_spec_t audit = {.name = "audit", .group = "audit", .create_group = true};
	rr_path_kind_t kind;
	rr_file_t f;
	uint32_t id = 0;
	uint64_t index = 0;

	/* A failed earlier run can leave the folder unreadable, and then clean cannot remove it. */
	if (rr_path_kind(TXLOG "/2", &kind) == RR_OK) {
		CHECK(chmod(TXLOG "/2", 0755) == 0);
	}

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_topic_create(srv, &bills, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);
	CHECK(rr_server_topic_create(srv, &audit, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);
	CHECK(standalone_runs(srv, 2) == 0 && standalone_runs(srv, 3) == 0);
	rr_server_destroy(srv);

	/* Run as root, the folder stays readable and the case proves nothing: it fails instead. */
	CHECK(chmod(TXLOG "/2", 0) == 0);
	CHECK(rr_file_open(TXLOG "/2/meta.mta", RR_FILE_READ, &f) != RR_OK);

	g_open_failed = 0;
	rr_log_set_sink(open_failed_sink, NULL);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_test_group(srv, 2, &tg) == RR_ERR_NOT_FOUND);
	CHECK(standalone_runs(srv, 3) == 0 && g_open_failed == 1);

	/* The folder is readable again: the group opens at the next try, after the wait. */
	rr_server_test_clock_hold(true);
	CHECK(chmod(TXLOG "/2", 0755) == 0);
	CHECK(tick_for(srv, 50) == 0);
	CHECK(rr_server_test_group(srv, 2, &tg) == RR_ERR_NOT_FOUND);
	rr_server_test_clock_advance(5000001u);
	CHECK(tick_for(srv, 50) == 0);
	rr_server_test_clock_hold(false);

	/* Opened, it still needs an election: a slow build takes longer than a fixed window. */
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (rr_server_test_group(srv, 2, &tg) != RR_OK || !tg.leader) {
		CHECK(tick_for(srv, 10) == 0);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < rrt_ms(20000) * 1000u);
	}

	rr_log_set_sink(NULL, NULL);
	CHECK(standalone_runs(srv, 2) == 0 && standalone_runs(srv, 3) == 0 && g_open_failed == 1);
	rr_server_destroy(srv);

	/* A damaged copy is held out and the node runs: only the group that can open is tried again. */
	static const uint8_t junk[64];

	CHECK(rr_file_open(TXLOG "/3/meta.mta", RR_FILE_WRITE, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, junk, sizeof(junk), 0) == RR_OK);
	rr_file_close(&f);
	CHECK(chmod(TXLOG "/2", 0) == 0);
	g_open_failed = 0;
	g_open_held = 0;
	rr_log_set_sink(open_failed_sink, NULL);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_test_group(srv, 2, &tg) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_test_group(srv, 3, &tg) == RR_ERR_NOT_FOUND);
	CHECK(g_open_failed == 2 && g_open_held == 1);
	rr_server_test_clock_hold(true);
	rr_server_test_clock_advance(5000001u);
	CHECK(tick_for(srv, 50) == 0);
	rr_server_test_clock_hold(false);
	rr_log_set_sink(NULL, NULL);
	CHECK(g_open_failed == 3 && g_open_held == 1);
	rr_server_destroy(srv);
	CHECK(chmod(TXLOG "/2", 0755) == 0);
#endif
	return 0;
}

/* A replicated file: the leader proposes, the entry applies, a stale version is refused. */
static int test_ext_file(void)
{
	static const uint8_t one[4] = {1, 2, 3, 4};
	static const uint8_t two[2] = {7, 8};
	static uint8_t big[4u * 1024u * 1024u + 1u];
	static rr_config_t cfg;
	char err[256];
	char text[1024];
	rr_server_t *srv = NULL;
	rr_server_extfile_spec_t sp = {0};
	uint8_t *got = NULL;
	size_t len = 0;
	uint32_t version = 0;
	uint64_t index = 0;
	uint64_t second = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	snprintf(text, sizeof(text), "%s2\n[logging]\nlevel = error\n", CONF_HEAD);
	CHECK(write_conf(text) == 0);
	rr_config_defaults(&cfg);
	CHECK(rr_config_load(&cfg, ROOT, CONF, err, sizeof(err)) == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	cfg.global.txlog_file_bytes = 4ull << 20;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_ext_file_get(srv, "alpha", "schemas", &version, &got, &len) ==
	      RR_ERR_NOT_FOUND);

	/* A new file: the version is 1 once the entry is applied. */
	sp.ext = "alpha";
	sp.name = "schemas";
	sp.data = one;
	sp.len = sizeof(one);
	CHECK(rr_server_ext_file_propose(srv, &sp, &index) == RR_OK && index != 0);

	/* One change of a file at a time: the next change of the same file waits for the first. */
	sp.expected_version = 1;
	CHECK(rr_server_ext_file_propose(srv, &sp, &second) == RR_ERR_TIMEOUT && second == 0);

	/* A change of another file, of this extension or of another one, does not wait. */
	{
		rr_server_extfile_spec_t other = sp;
		uint64_t third = 0;

		other.expected_version = 0;
		other.name = "other";
		CHECK(rr_server_ext_file_propose(srv, &other, &second) == RR_OK && second > index);
		other.ext = "beta";
		other.name = "schemas";
		CHECK(rr_server_ext_file_propose(srv, &other, &third) == RR_OK && third > second);
		other.ext = "alpha";
		other.name = "other";
		CHECK(rr_server_ext_file_propose(srv, &other, &second) == RR_ERR_TIMEOUT);
		CHECK(run_cluster(srv, third) == 0);
	}

	CHECK(run_cluster(srv, index) == 0);
	CHECK(rr_server_ext_file_get(srv, "alpha", "schemas", &version, &got, &len) == RR_OK);
	CHECK(version == 1 && len == sizeof(one) && memcmp(got, one, len) == 0);
	rr_free(got);

	/* The version that the caller read must match: 0 for the existing file is a conflict. */
	sp.expected_version = 0;
	CHECK(rr_server_ext_file_propose(srv, &sp, &second) == RR_ERR_CONFLICT && second == 0);
	sp.expected_version = 1;
	sp.data = two;
	sp.len = sizeof(two);
	CHECK(rr_server_ext_file_propose(srv, &sp, &index) == RR_OK);
	CHECK(run_cluster(srv, index) == 0);
	CHECK(rr_server_ext_file_get(srv, "alpha", "schemas", &version, &got, &len) == RR_OK);
	CHECK(version == 2 && len == sizeof(two) && memcmp(got, two, len) == 0);
	rr_free(got);

	/* Bad names and sizes are refused before anything is proposed. */
	sp.ext = "Bad Name";
	CHECK(rr_server_ext_file_propose(srv, &sp, &second) == RR_ERR_INVALID);
	sp.ext = "alpha";
	sp.name = ".hidden";
	CHECK(rr_server_ext_file_propose(srv, &sp, &second) == RR_ERR_INVALID);
	sp.name = "schemas";
	sp.data = big;
	sp.len = sizeof(big);
	CHECK(rr_server_ext_file_propose(srv, &sp, &second) == RR_ERR_LIMIT);
	sp.data = NULL;
	sp.len = 3;
	CHECK(rr_server_ext_file_propose(srv, &sp, &second) == RR_ERR_INVALID);

	/* The file and its version survive a restart. */
	rr_server_destroy(srv);
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_ext_file_get(srv, "alpha", "schemas", &version, &got, &len) == RR_OK);
	CHECK(version == 2 && len == sizeof(two));
	rr_free(got);

	/* A remove needs the version, and the next write is a new file. */
	memset(&sp, 0, sizeof(sp));
	sp.ext = "alpha";
	sp.name = "schemas";
	sp.remove = true;
	sp.expected_version = 1;
	CHECK(rr_server_ext_file_propose(srv, &sp, &second) == RR_ERR_CONFLICT);
	sp.expected_version = 2;
	CHECK(rr_server_ext_file_propose(srv, &sp, &index) == RR_OK);
	CHECK(run_cluster(srv, index) == 0);
	CHECK(rr_server_ext_file_get(srv, "alpha", "schemas", &version, &got, &len) ==
	      RR_ERR_NOT_FOUND);
	sp.remove = false;
	sp.data = one;
	sp.len = sizeof(one);

	/* The marker keeps the version going up: a writer that still holds an old version is stale. */
	sp.expected_version = 0;
	CHECK(rr_server_ext_file_propose(srv, &sp, &second) == RR_ERR_CONFLICT);
	sp.expected_version = 2;
	CHECK(rr_server_ext_file_propose(srv, &sp, &second) == RR_ERR_CONFLICT);
	sp.expected_version = 3;
	CHECK(rr_server_ext_file_propose(srv, &sp, &index) == RR_OK && run_cluster(srv, index) == 0);
	CHECK(rr_server_ext_file_get(srv, "alpha", "schemas", &version, &got, &len) == RR_OK);
	CHECK(version == 4);
	rr_free(got);
	rr_server_destroy(srv);
	return 0;
}

/* Every setting that the file reloads has code that applies it. */
static int test_reload_table(void)
{
	size_t live = 0;

	for (size_t i = 0; i < rr_config_key_count(); i++) {
		const char *section;
		const char *name;

		CHECK(rr_config_key_name(i, &section, &name));

		if (rr_config_reload_class(section, name) == RR_RELOAD_LIVE) {
			live++;
			CHECK(rr_server_reload_handles(section, name));
		} else {
			CHECK(!rr_server_reload_handles(section, name));
		}
	}

	CHECK(live == 41);
	return 0;
}

static int test_run_and_stop(void)
{
	static rr_config_t cfg;
	runner_t r = {NULL, RR_ERR_INVALID};
	rr_thread_t th;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	CHECK(rr_server_create(&cfg, &r.srv) == RR_OK);
	CHECK(rr_thread_create(&th, run_main, &r) == RR_OK);

	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	do {
		CHECK(rr_clock_monotonic_us(&now) == RR_OK);
	} while (now - start < 50000u);

	rr_server_stop(r.srv);
	CHECK(rr_thread_join(&th, NULL) == RR_OK && r.st == RR_OK);
	rr_server_destroy(r.srv);
	return 0;
}

/* Fake reports: node 1 has "a" and "b", node 2 has "a" only, node 3 is not known. */
static int fake_state(void *ctx, int32_t node, const char *name)
{
	(void) ctx;

	if (node == 1) {
		return 1;
	}

	if (node == 2) {
		return strcmp(name, "a") == 0 ? 1 : 0;
	}

	return -1;
}

/* The pre-check refuses when a member lacks a name or is not known, and force bypasses it. */
static int test_ext_precheck(void)
{
	const int32_t one[] = {1};
	const int32_t two[] = {1, 2};
	const int32_t three[] = {1, 2, 3};
	const char *a[] = {"a"};
	const char *ab[] = {"a", "b"};
	rr_server_ext_gap_t gap;

	CHECK(rr_server_ext_precheck(one, 1, ab, 2, false, fake_state, NULL, NULL) == RR_OK);
	CHECK(rr_server_ext_precheck(two, 2, a, 1, false, fake_state, NULL, NULL) == RR_OK);

	memset(&gap, 0, sizeof(gap));
	CHECK(rr_server_ext_precheck(two, 2, ab, 2, false, fake_state, NULL, &gap) ==
	      RR_ERR_EXT_MISSING);
	CHECK(gap.node == 2 && strcmp(gap.name, "b") == 0 && gap.state == 0);

	memset(&gap, 0, sizeof(gap));
	CHECK(rr_server_ext_precheck(three, 3, a, 1, false, fake_state, NULL, &gap) ==
	      RR_ERR_EXT_MISSING);
	CHECK(gap.node == 3 && strcmp(gap.name, "a") == 0 && gap.state == -1);

	memset(&gap, 0, sizeof(gap));
	CHECK(rr_server_ext_precheck(three, 3, ab, 2, true, fake_state, NULL, &gap) == RR_OK);
	CHECK(gap.node == 2 && gap.state == 0);

	/* A node that lacks a name is reported before an earlier one that is not known. */
	const int32_t late[] = {3, 1, 2};

	memset(&gap, 0, sizeof(gap));
	CHECK(rr_server_ext_precheck(late, 3, ab, 2, false, fake_state, NULL, &gap) ==
	      RR_ERR_EXT_MISSING);
	CHECK(gap.node == 2 && strcmp(gap.name, "b") == 0 && gap.state == 0);
	memset(&gap, 0, sizeof(gap));
	CHECK(rr_server_ext_precheck(late, 3, ab, 2, true, fake_state, NULL, &gap) == RR_OK);
	CHECK(gap.node == 2 && gap.state == 0);
	memset(&gap, 0, sizeof(gap));
	CHECK(rr_server_ext_precheck(late, 2, ab, 2, false, fake_state, NULL, &gap) ==
	      RR_ERR_EXT_MISSING);
	CHECK(gap.node == 3 && strcmp(gap.name, "a") == 0 && gap.state == -1);

	CHECK(rr_server_ext_precheck(three, 3, NULL, 0, false, fake_state, NULL, NULL) == RR_OK);
	CHECK(rr_server_ext_precheck(NULL, 0, ab, 2, false, fake_state, NULL, NULL) == RR_OK);
	CHECK(rr_server_ext_precheck(three, 3, ab, 2, false, NULL, NULL, NULL) == RR_ERR_INVALID);
	return 0;
}

#define SNAP_TOPIC "orders"
#define SNAP_DIR TOPICS "/1/" SNAP_TOPIC

static uint64_t size_of_file(const char *path)
{
	rr_file_t f;
	uint64_t n = UINT64_MAX;

	if (rr_file_open(path, RR_FILE_READ, &f) != RR_OK) {
		return UINT64_MAX;
	}

	if (rr_file_size(&f, &n) != RR_OK) {
		n = UINT64_MAX;
	}

	rr_file_close(&f);
	return n;
}

static int read_header(const char *path, uint8_t raw[RR_FILE_HEADER_BYTES])
{
	rr_file_t f;
	size_t n = 0;

	CHECK(rr_file_open(path, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_pread(&f, raw, RR_FILE_HEADER_BYTES, 0, &n) == RR_OK &&
	      n == RR_FILE_HEADER_BYTES);
	rr_file_close(&f);
	return 0;
}

static int write_at(const char *path, const void *buf, size_t len, uint64_t off)
{
	rr_file_t f;

	CHECK(rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE | RR_FILE_CREATE, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, buf, len, off) == RR_OK && rr_file_sync(&f) == RR_OK);
	rr_file_close(&f);
	return 0;
}

#ifdef RR_TEST_HOOKS
/* Start with group 2 damaged: it is held out, group 3 runs, and group 2 is not tried again. */
static int group_2_held(const rr_config_t *cfg)
{
	static rr_server_test_group_t tg;
	rr_server_t *srv = NULL;

	g_open_failed = 0;
	g_open_held = 0;
	rr_log_set_sink(open_failed_sink, NULL);
	CHECK(rr_server_create(cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_test_group(srv, 2, &tg) == RR_ERR_NOT_FOUND && standalone_runs(srv, 3) == 0);
	CHECK(g_open_failed == 1 && g_open_held == 1);
	rr_server_test_clock_hold(true);

	for (int i = 0; i < 3; i++) {
		rr_server_test_clock_advance(5000001u);
		CHECK(tick_for(srv, 50) == 0);
	}

	rr_server_test_clock_hold(false);
	rr_log_set_sink(NULL, NULL);
	CHECK(rr_server_test_group(srv, 2, &tg) == RR_ERR_NOT_FOUND);
	CHECK(g_open_failed == 1 && g_open_held == 1);
	rr_server_destroy(srv);
	return 0;
}
#endif

/*
 * A segment from another format version, or with the header of another topic, cannot open while
 * the node runs: its group is held out until a restart, and opens once the file is back.
 */
#ifdef RR_TEST_HOOKS
static int g_gap_removes;
static int g_topic_not_found;

static void gap_remove(void *ctx, const char *topic_dir)
{
	RR_UNUSED(ctx);

	if (g_gap_removes > 0) {
		g_gap_removes--;
		rm_dir(topic_dir);
	}
}

static void gap_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];
	char want[64];

	open_failed_sink(ctx, level, line, len);
	memcpy(buf, line, len);
	buf[len] = '\0';
	snprintf(want, sizeof(want), "cannot open a topic segment, status %d ", (int) RR_ERR_NOT_FOUND);
	g_topic_not_found += level == RR_LOG_ERROR && strstr(buf, want) != NULL;
}
#endif

/*
 * The topic folder is removed between its creation and the partition opens: the open fails with
 * NOT_FOUND and makes no file. A group open tries again after the wait; an apply stops.
 */
static int test_topic_folder_removed(void)
{
#ifdef RR_TEST_HOOKS
	static rr_server_test_group_t tg;
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	rr_server_topic_spec_t bills = {.name = "bills", .group = "billing", .create_group = true};
	rr_server_topic_spec_t orders = {.name = "orders", .partition_count = 1};
	rr_path_kind_t kind = RR_PATH_OTHER;
	uint32_t id = 0;
	uint64_t index = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_topic_create(srv, &bills, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);
	CHECK(standalone_runs(srv, 2) == 0);
	rr_server_destroy(srv);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_test_group(srv, 2, &tg) == RR_OK && tg.checkpoint_index > 0);
	g_open_failed = 0;
	g_open_held = 0;
	g_topic_not_found = 0;
	g_gap_removes = 1;
	rr_log_set_sink(gap_sink, NULL);
	rr_server_test_topic_open_gap(srv, gap_remove, NULL);
	rr_server_test_clock_hold(true);
	rr_server_test_close_group(srv, 2);
	CHECK(tick_for(srv, 50) == 0);
	CHECK(rr_server_test_group(srv, 2, &tg) == RR_ERR_NOT_FOUND);
	CHECK(g_gap_removes == 0 && g_topic_not_found == 1);
	CHECK(g_open_failed == 1 && g_open_held == 0);
	rr_server_test_clock_advance(5000001u);
	CHECK(tick_for(srv, 50) == 0);
	CHECK(rr_server_test_group(srv, 2, &tg) == RR_OK);

	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (rr_server_test_group(srv, 2, &tg) != RR_OK || !tg.leader) {
		CHECK(tick_for(srv, 10) == 0);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < rrt_ms(20000) * 1000u);
	}

	CHECK(standalone_runs(srv, 2) == 0);
	CHECK(rr_path_kind(TOPICS "/2/bills" SEG_FILE, &kind) == RR_OK && kind == RR_PATH_FILE);
	rr_server_test_clock_hold(false);

	g_gap_removes = 1;
	CHECK(rr_server_topic_create(srv, &orders, &id, &index) == RR_OK);
	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (g_topic_not_found < 2 && rr_server_tick(srv) == RR_OK) {
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < 5000000u);
	}

	CHECK(g_gap_removes == 0 && g_topic_not_found == 2);
	CHECK(!rr_server_topic_settled(srv, index, id));
	CHECK(rr_path_kind(TOPICS "/1/orders", &kind) == RR_ERR_NOT_FOUND);
	rr_server_test_topic_open_gap(srv, NULL, NULL);
	rr_log_set_sink(NULL, NULL);
	rr_server_destroy(srv);
#endif
	return 0;
}

static int test_group_open_lasting(void)
{
#ifdef RR_TEST_HOOKS
	static rr_server_test_group_t tg;
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	rr_server_topic_spec_t bills = {.name = "bills", .group = "billing", .create_group = true};
	rr_server_topic_spec_t audit = {.name = "audit", .group = "audit", .create_group = true};
	uint8_t raw[RR_FILE_HEADER_BYTES];
	uint8_t bad[RR_FILE_HEADER_BYTES];
	rr_file_header_t h;
	uint32_t id = 0;
	uint64_t index = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_topic_create(srv, &bills, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);
	CHECK(rr_server_topic_create(srv, &audit, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);
	CHECK(standalone_runs(srv, 2) == 0 && standalone_runs(srv, 3) == 0);
	rr_server_destroy(srv);
	CHECK(read_header(TOPICS "/2/bills" SEG_FILE, raw) == 0);

	/* Another format version: the header CRC is right, so the file is whole. */
	memcpy(bad, raw, sizeof(bad));
	rr_put_le16(bad + 4, (uint16_t) (RR_FILE_VERSION + 1u));
	rr_put_le32(bad + RR_FILE_HEADER_BYTES - 4u, rr_crc32c(bad, RR_FILE_HEADER_BYTES - 4u));
	CHECK(write_at(TOPICS "/2/bills" SEG_FILE, bad, sizeof(bad), 0) == 0);
	CHECK(group_2_held(&cfg) == 0);

	/* The header of another topic. */
	CHECK(rr_file_header_decode(raw, &h) == RR_OK);
	h.topic_id += 98;
	rr_file_header_encode(&h, bad);
	CHECK(write_at(TOPICS "/2/bills" SEG_FILE, bad, sizeof(bad), 0) == 0);
	CHECK(group_2_held(&cfg) == 0);

	/* With the file back, a restart opens the group. */
	CHECK(write_at(TOPICS "/2/bills" SEG_FILE, raw, sizeof(raw), 0) == 0);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);

	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (rr_server_test_group(srv, 2, &tg) != RR_OK || !tg.leader) {
		CHECK(tick_for(srv, 10) == 0);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < rrt_ms(20000) * 1000u);
	}

	CHECK(standalone_runs(srv, 2) == 0 && standalone_runs(srv, 3) == 0);
	rr_server_destroy(srv);
#endif
	return 0;
}

/* The applied entry cannot be read: a failure that can clear is tried again, a missing one holds.
 */
static int test_group_open_applied_read(void)
{
#ifdef RR_TEST_HOOKS
	static rr_server_test_group_t tg;
	static rr_config_t cfg;
	static const rr_status_t clears[] = {RR_ERR_IO, RR_ERR_NOMEM, RR_ERR_CRYPTO};
	rr_server_t *srv = NULL;
	rr_server_topic_spec_t bills = {.name = "bills", .group = "billing", .create_group = true};
	uint32_t id = 0;
	uint64_t index = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_topic_create(srv, &bills, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);
	CHECK(standalone_runs(srv, 2) == 0);
	rr_server_destroy(srv);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_test_group(srv, 2, &tg) == RR_OK && tg.checkpoint_index > 0);
	g_open_failed = 0;
	g_open_held = 0;
	rr_log_set_sink(open_failed_sink, NULL);
	rr_server_test_clock_hold(true);

	for (size_t i = 0; i < sizeof(clears) / sizeof(clears[0]); i++) {
		rr_server_test_applied_read_fail(srv, clears[i]);
		rr_server_test_close_group(srv, 2);
		CHECK(tick_for(srv, 50) == 0);
		CHECK(rr_server_test_group(srv, 2, &tg) == RR_ERR_NOT_FOUND);
		CHECK(g_open_failed == (int) i + 1 && g_open_held == 0);
		rr_server_test_applied_read_fail(srv, RR_OK);
		rr_server_test_clock_advance(5000001u);
		CHECK(tick_for(srv, 50) == 0);
		CHECK(rr_server_test_group(srv, 2, &tg) == RR_OK);
	}

	rr_server_test_applied_read_fail(srv, RR_ERR_NOT_FOUND);
	rr_server_test_close_group(srv, 2);
	CHECK(tick_for(srv, 50) == 0);
	rr_server_test_applied_read_fail(srv, RR_OK);
	rr_server_test_clock_advance(5000001u);
	CHECK(tick_for(srv, 50) == 0);
	CHECK(rr_server_test_group(srv, 2, &tg) == RR_ERR_NOT_FOUND);
	CHECK(g_open_failed == 4 && g_open_held == 1);
	rr_server_test_clock_hold(false);
	rr_log_set_sink(NULL, NULL);
	rr_server_destroy(srv);
#endif
	return 0;
}

static int truncate_file(const char *path, uint64_t len)
{
	rr_file_t f;

	CHECK(rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE, &f) == RR_OK);
	CHECK(rr_file_truncate(&f, len) == RR_OK);
	rr_file_close(&f);
	return 0;
}

/* Every listed file exists, is cut right and carries its own key. */
static int snap_check(const rr_snapshot_t *s, bool encrypted, const rr_meta_t *m)
{
	uint8_t kek[RR_KEY_BYTES];
	size_t last[2] = {SIZE_MAX, SIZE_MAX};

	CHECK(!encrypted || rr_crypto_load_kek(KEK, kek) == RR_OK);

	for (size_t i = 0; i < s->file_count; i++) {
		const rr_snapshot_file_t *f = &s->files[i];
		char rel[300];
		char path[400];
		uint8_t raw[RR_FILE_HEADER_BYTES];
		uint8_t zero[RR_KEY_BYTES] = {0};
		rr_file_header_t h;

		CHECK(f->name_len < sizeof(rel));
		memcpy(rel, rr_snapshot_file_name(s, i), f->name_len);
		rel[f->name_len] = '\0';
		CHECK(strncmp(rel, SNAP_TOPIC "/0000", 11) == 0 && rel[11] >= '0' && rel[11] <= '1');
		last[rel[11] - '0'] = i;

		snprintf(path, sizeof(path), "%s/1/%s", TOPICS, rel);

		uint64_t size = size_of_file(path);

		CHECK(size != UINT64_MAX && f->length >= RR_FILE_HEADER_BYTES && f->length <= size);
		CHECK((f->flags & RR_SNAPSHOT_FILE_ENCRYPTED) == (encrypted ? 1u : 0u));
		CHECK(read_header(path, raw) == 0 && rr_file_header_decode(raw, &h) == RR_OK);

		if (encrypted) {
			uint8_t dek[RR_KEY_BYTES];

			CHECK(rr_crypto_unwrap_key(kek, h.wrapped_dek, dek) == RR_OK);
			CHECK(memcmp(dek, f->dek, RR_KEY_BYTES) == 0 && memcmp(dek, zero, sizeof(zero)) != 0);
		} else {
			CHECK(memcmp(f->dek, zero, sizeof(zero)) == 0);
		}
	}

	for (uint32_t p = 0; p < 2; p++) {
		CHECK(last[p] != SIZE_MAX);
		CHECK(s->files[last[p]].length == m->topics[0].active_bytes[p]);
	}

	/* A finished file is sent whole. */
	for (size_t i = 0; i < s->file_count; i++) {
		if (i == last[0] || i == last[1]) {
			continue;
		}

		char path[400];

		snprintf(path, sizeof(path), "%s/1/%.*s", TOPICS, (int) s->files[i].name_len,
		         rr_snapshot_file_name(s, i));
		CHECK(size_of_file(path) == s->files[i].length);
	}

	return 0;
}

static int snap_same(const rr_snapshot_t *a, const rr_snapshot_t *b)
{
	CHECK(a->file_count == b->file_count && a->names_len == b->names_len);
	CHECK(memcmp(a->files, b->files, a->file_count * sizeof(*a->files)) == 0);
	CHECK(memcmp(a->names, b->names, a->names_len) == 0);
	return 0;
}

static int snap_header_cases(rr_server_t *srv, bool encrypted, const char *apath)
{
	uint8_t raw[RR_FILE_HEADER_BYTES];
	uint8_t bad[RR_FILE_HEADER_BYTES];
	rr_file_header_t h;
	rr_snapshot_t s;

	CHECK(read_header(apath, raw) == 0 && rr_file_header_decode(raw, &h) == RR_OK);

	/* The header of another topic. */
	h.topic_id += 98;
	rr_file_header_encode(&h, bad);
	CHECK(write_at(apath, bad, sizeof(bad), 0) == 0);
	CHECK(rr_snapshot_build(srv, RR_GROUP_DEFAULT_ID, &s) == RR_ERR_CORRUPT);
	rr_snapshot_free(&s);
	CHECK(write_at(apath, raw, sizeof(raw), 0) == 0);

	if (encrypted) {
		/* A key that another KEK wrapped: the right KEK cannot open it. */
		uint8_t kek[RR_KEY_BYTES];
		uint8_t other[RR_KEY_BYTES];
		uint8_t dek[RR_KEY_BYTES];

		CHECK(rr_file_header_decode(raw, &h) == RR_OK && rr_crypto_load_kek(KEK, kek) == RR_OK);
		CHECK(rr_crypto_unwrap_key(kek, h.wrapped_dek, dek) == RR_OK);
		CHECK(rr_crypto_random(other, sizeof(other)) == RR_OK);
		CHECK(rr_crypto_wrap_key(other, dek, h.wrapped_dek) == RR_OK);
		rr_file_header_encode(&h, bad);
		CHECK(write_at(apath, bad, sizeof(bad), 0) == 0);
		CHECK(rr_snapshot_build(srv, RR_GROUP_DEFAULT_ID, &s) == RR_ERR_CRYPTO);
		rr_snapshot_free(&s);
		CHECK(write_at(apath, raw, sizeof(raw), 0) == 0);
	}

	return 0;
}

static int test_snapshot(bool encrypted)
{
	static rr_config_t cfg;
	static uint8_t before[65536];
	rr_server_t *srv = NULL;
	rr_server_topic_spec_t spec = {0};
	rr_snapshot_t s;
	rr_snapshot_t s2;
	rr_meta_t m;
	rr_meta_t z;
	uint32_t id = 0;
	uint64_t index = 0;
	size_t meta_len = 0;
	uint64_t *bases = NULL;
	size_t count = 0;
	char apath[400];
	char jpath[400];
	FILE *fp = NULL;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, encrypted);
	cfg.global.checkpoint_interval_ms = 50;
	cfg.global.segment_bytes_min = 1;

	if (encrypted) {
		CHECK(rr_crypto_create_kek(KEK) == RR_OK);
	}

	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	spec.name = SNAP_TOPIC;
	spec.partition_count = 2;
	spec.segment_bytes = 1024;
	CHECK(rr_server_topic_create(srv, &spec, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);

	for (uint8_t k = 1; k <= 40; k++) {
		CHECK(commit_to_topic(srv, id, k, k) == 0);
	}

	CHECK(tick_checkpoint(srv, 300) == 0);
	CHECK(rr_server_snapshot_index(srv, RR_GROUP_DEFAULT_ID) ==
	      rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID));
	CHECK(rr_server_checkpoint_index(srv, RR_GROUP_DEFAULT_ID) ==
	      rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID));

	CHECK(rr_snapshot_build(srv, RR_GROUP_DEFAULT_ID, &s) == RR_OK);
	CHECK(s.index == rr_server_snapshot_index(srv, RR_GROUP_DEFAULT_ID) && s.term > 0);
	fp = fopen(META, "rb");
	CHECK(fp != NULL);
	meta_len = fread(before, 1, sizeof(before), fp);
	fclose(fp);
	CHECK(s.meta_len == meta_len && memcmp(s.meta, before, meta_len) == 0);
	CHECK(rr_meta_load(GROUP_DIR, 1, &m) == RR_OK && m.topic_count == 1 &&
	      m.applied_index == s.index);
	CHECK(s.file_count > 2);
	CHECK(snap_check(&s, encrypted, &m) == 0);

	/* The open file grows and a later file starts: the manifest stays. */
	CHECK(rr_segment_list(SNAP_DIR, 0, &bases, &count) == RR_OK && count > 1);
	CHECK(rr_segment_file_path(SNAP_DIR, 0, bases[count - 1], apath, sizeof(apath)) == RR_OK);
	CHECK(bases[count - 1] < m.topics[0].next_offsets[0]);

	uint64_t grown = size_of_file(apath);
	uint8_t junk[500];

	memset(junk, 0x5a, sizeof(junk));
	CHECK(write_at(apath, junk, sizeof(junk), grown) == 0);

	for (uint64_t extra = 0; extra <= 100; extra += 100) {
		CHECK(rr_segment_file_path(SNAP_DIR, 0, m.topics[0].next_offsets[0] + extra, jpath,
		                           sizeof(jpath)) == RR_OK);
		CHECK(write_at(jpath, junk, sizeof(junk), 0) == 0);
	}

	CHECK(rr_snapshot_build(srv, RR_GROUP_DEFAULT_ID, &s2) == RR_OK && snap_same(&s, &s2) == 0);
	rr_snapshot_free(&s2);
	CHECK(rr_file_unlink(jpath) == RR_OK);
	CHECK(rr_segment_file_path(SNAP_DIR, 0, m.topics[0].next_offsets[0], jpath, sizeof(jpath)) ==
	      RR_OK);
	CHECK(rr_file_unlink(jpath) == RR_OK);
	CHECK(truncate_file(apath, grown) == 0);

	CHECK(snap_header_cases(srv, encrypted, apath) == 0);

	/* A checkpoint with no recorded length, and one at another index. */
	uint64_t zeros[2] = {0, 0};

	CHECK(rr_meta_load(GROUP_DIR, 1, &z) == RR_OK);
	CHECK(rr_meta_set_topic_active_bytes(&z, id, zeros, 2) == RR_OK);
	CHECK(rr_meta_save(GROUP_DIR, &z) == RR_OK);
	CHECK(rr_snapshot_build(srv, RR_GROUP_DEFAULT_ID, &s2) == RR_ERR_CORRUPT);
	rr_snapshot_free(&s2);
	CHECK(rr_meta_set_topic_active_bytes(&z, id, m.topics[0].active_bytes, 2) == RR_OK);
	z.applied_index = m.applied_index - 1;
	CHECK(rr_meta_save(GROUP_DIR, &z) == RR_OK);
	CHECK(rr_snapshot_build(srv, RR_GROUP_DEFAULT_ID, &s2) == RR_ERR_CONFLICT);
	rr_snapshot_free(&s2);
	rr_meta_free(&z);
	CHECK(rr_meta_save(GROUP_DIR, &m) == RR_OK);
	CHECK(rr_snapshot_build(srv, RR_GROUP_DEFAULT_ID, &s2) == RR_OK && snap_same(&s, &s2) == 0);
	rr_snapshot_free(&s2);

	/* A listed topic without a folder. */
	CHECK(rr_file_rename(SNAP_DIR, SNAP_DIR ".x") == RR_OK);
	CHECK(rr_snapshot_build(srv, RR_GROUP_DEFAULT_ID, &s2) == RR_ERR_CORRUPT);
	rr_snapshot_free(&s2);
	CHECK(rr_file_rename(SNAP_DIR ".x", SNAP_DIR) == RR_OK);

	/* The open file is shorter than the checkpoint recorded. */
	CHECK(truncate_file(apath, RR_FILE_HEADER_BYTES + 1u) == 0);
	CHECK(rr_snapshot_build(srv, RR_GROUP_DEFAULT_ID, &s2) == RR_ERR_CORRUPT);
	rr_snapshot_free(&s2);

	rr_free(bases);
	rr_snapshot_free(&s);
	rr_meta_free(&m);
	rr_server_destroy(srv);
	return 0;
}

/* No manifest is built while the saved checkpoint holds a prepared transaction. */
static int test_snapshot_prepared(void)
{
	static const uint8_t value[1] = {7};
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	rr_snapshot_t s;
	rr_meta_t meta;
	rr_txn_msg_t m = {0};
	rr_txn_payload_t p = {0};
	uint8_t buf[256];
	size_t len = 0;
	uint32_t id = 0;
	uint64_t prepared = 0;
	uint64_t index = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	cfg.global.checkpoint_interval_ms = 50;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(create_topic(srv, SNAP_TOPIC, 1, &id) == 0);
	CHECK(commit_to_topic(srv, id, 1, 1) == 0);

	m.topic_id = id;
	memset(m.rec.idem_key, 2, RR_IDEM_KEY_BYTES);
	m.rec.value = value;
	m.rec.value_len = 1;
	p.producer_id = 1;
	p.txn_seq = 2;
	p.msgs = &m;
	p.msg_count = 1;
	CHECK(rr_txn_payload_encode(&p, buf, sizeof(buf), &len) == RR_OK);
	CHECK(rr_server_prepare_encoded(srv, RR_GROUP_DEFAULT_ID, "p", 1, 2, 1,
	                                buf + RR_TXN_PAYLOAD_FIXED_BYTES,
	                                len - RR_TXN_PAYLOAD_FIXED_BYTES, &prepared) == RR_OK);
	CHECK(run_to(srv, prepared) == 0);
	CHECK(tick_checkpoint(srv, 300) == 0);
	CHECK(rr_meta_load(GROUP_DIR, 1, &meta) == RR_OK && meta.prepared_count == 1 &&
	      meta.prepared[0].index == prepared);
	rr_meta_free(&meta);
	CHECK(rr_snapshot_build(srv, RR_GROUP_DEFAULT_ID, &s) == RR_ERR_CONFLICT);
	CHECK(s.meta == NULL && s.files == NULL);
	rr_snapshot_free(&s);

	CHECK(rr_server_decide(srv, RR_GROUP_DEFAULT_ID, true, prepared, 1, 2, &index) == RR_OK);
	CHECK(run_to(srv, index) == 0);
	CHECK(tick_checkpoint(srv, 300) == 0);
	CHECK(rr_snapshot_build(srv, RR_GROUP_DEFAULT_ID, &s) == RR_OK && s.index >= index);
	rr_snapshot_free(&s);
	rr_server_destroy(srv);
	return 0;
}

static uint8_t g_stream[1u << 20];
static uint8_t g_chunk[1u << 20];

static int read_stream(rr_server_t *srv, const rr_snapshot_t *s, size_t chunk)
{
	uint64_t off = 0;
	bool last = false;

	CHECK(s->stream_len <= sizeof(g_stream));

	while (!last) {
		size_t len = 0;

		CHECK(rr_snapshot_read(srv, s, off, g_chunk, chunk, &len, &last) == RR_OK);
		CHECK(len > 0 || last);
		CHECK(len == chunk || last);
		memcpy(g_stream + off, g_chunk, len);
		off += len;
	}

	CHECK(off == s->stream_len);
	return 0;
}

/* The stream holds the head, the meta bytes, and each record with the file bytes. */
static int stream_verify(const rr_snapshot_t *s)
{
	const uint8_t *st = g_stream;

	CHECK(rr_get_le32(st) == RR_SNAPSHOT_MAGIC && rr_get_le32(st + 4) == RR_SNAPSHOT_VERSION);
	CHECK(rr_get_le64(st + 8) == s->index && rr_get_le64(st + 16) == s->term);
	CHECK(rr_get_le64(st + 24) == s->meta_len && rr_get_le32(st + 32) == s->file_count);
	CHECK(s->group_id != 0 && rr_get_le32(st + 36) == s->group_id);
	CHECK(rr_get_le32(st + 40) == rr_crc32c(st, 40));
	CHECK(memcmp(st + RR_SNAPSHOT_HEAD_BYTES, s->meta, s->meta_len) == 0);

	uint64_t pos = RR_SNAPSHOT_HEAD_BYTES + s->meta_len;

	for (size_t i = 0; i < s->file_count; i++) {
		const rr_snapshot_file_t *f = &s->files[i];
		char path[400];
		size_t nl = (size_t) st[pos] | ((size_t) st[pos + 1] << 8);
		uint64_t at = pos + 11 + nl;
		size_t got = 0;
		rr_file_t file;

		CHECK(f->stream_off == pos);
		CHECK(nl == f->name_len && memcmp(st + pos + 2, rr_snapshot_file_name(s, i), nl) == 0);
		CHECK(rr_get_le64(st + pos + 2 + nl) == f->length && st[pos + 10 + nl] == f->flags);

		if ((f->flags & RR_SNAPSHOT_FILE_ENCRYPTED) != 0) {
			CHECK(memcmp(st + at, f->dek, RR_KEY_BYTES) == 0);
			at += RR_KEY_BYTES;
		}

		if ((f->flags & RR_SNAPSHOT_FILE_STAGED) != 0) {
			snprintf(path, sizeof(path), "%s/groups/1/snapshot-stage/%llu/%.*s", ROOT,
			         (unsigned long long) s->index, (int) nl, rr_snapshot_file_name(s, i));
		} else {
			snprintf(path, sizeof(path), "%s/1/%.*s", TOPICS, (int) nl,
			         rr_snapshot_file_name(s, i));
		}

		CHECK(f->length <= sizeof(g_chunk));
		CHECK(rr_file_open(path, RR_FILE_READ, &file) == RR_OK);
		CHECK(rr_file_pread(&file, g_chunk, (size_t) f->length, 0, &got) == RR_OK);
		rr_file_close(&file);
		CHECK(got == f->length && memcmp(st + at, g_chunk, got) == 0);
		pos = at + f->length;
	}

	CHECK(pos == s->stream_len);
	return 0;
}

static int snap_server(rr_config_t *cfg, bool encrypted, rr_server_t **srv, uint32_t *id,
                       uint64_t retention_ms)
{
	rr_server_topic_spec_t spec = {0};
	uint64_t index = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(cfg, encrypted);
	cfg->global.checkpoint_interval_ms = 50;
	cfg->global.segment_bytes_min = 1;

	if (retention_ms != 0) {
		cfg->global.retention_check_interval_ms = 1000;
	}

	if (encrypted) {
		CHECK(rr_crypto_create_kek(KEK) == RR_OK);
	}

	CHECK(rr_server_create(cfg, srv) == RR_OK);
	spec.name = SNAP_TOPIC;
	spec.partition_count = 2;
	spec.segment_bytes = 1024;
	spec.retention_ms = retention_ms;
	CHECK(rr_server_topic_create(*srv, &spec, id, &index) == RR_OK);
	CHECK(run_topic(*srv, index, *id) == 0);

	for (uint8_t k = 1; k <= 40; k++) {
		CHECK(commit_to_topic(*srv, *id, k, k) == 0);
	}

	CHECK(tick_checkpoint(*srv, 300) == 0);
	return 0;
}

static int test_snapshot_stream(bool encrypted)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	const rr_snapshot_t *s = NULL;
	const rr_snapshot_t *again = NULL;
	uint32_t id = 0;
	size_t len = 0;
	bool last = false;

	CHECK(snap_server(&cfg, encrypted, &srv, &id, 0) == 0);
	CHECK(rr_snapshot_acquire(srv, RR_GROUP_DEFAULT_ID, &s) == RR_OK);
	CHECK(rr_snapshot_acquire(srv, RR_GROUP_DEFAULT_ID, &again) == RR_OK && again == s);
	CHECK(s->index == rr_server_snapshot_index(srv, RR_GROUP_DEFAULT_ID));

	/* The same bytes at every chunk size, with the boundaries in the middle of parts. */
	CHECK(read_stream(srv, s, 1u << 20) == 0 && stream_verify(s) == 0);
	CHECK(read_stream(srv, s, 1000) == 0 && stream_verify(s) == 0);
	CHECK(read_stream(srv, s, 7) == 0 && stream_verify(s) == 0);

	/* The end of the stream. */
	CHECK(rr_snapshot_read(srv, s, s->stream_len, g_chunk, 16, &len, &last) == RR_OK);
	CHECK(len == 0 && last);
	CHECK(rr_snapshot_read(srv, s, s->stream_len + 1, g_chunk, 16, &len, &last) == RR_ERR_INVALID);
	CHECK(rr_snapshot_read(srv, s, s->stream_len - 1, g_chunk, 16, &len, &last) == RR_OK);
	CHECK(len == 1 && last);

	/* A newer checkpoint gives a new manifest. */
	uint64_t old_index = s->index;

	CHECK(commit_to_topic(srv, id, 100, 100) == 0 && tick_checkpoint(srv, 300) == 0);
	CHECK(rr_snapshot_acquire(srv, RR_GROUP_DEFAULT_ID, &s) == RR_OK);
	CHECK(s->index > old_index && s->index == rr_server_snapshot_index(srv, RR_GROUP_DEFAULT_ID));
	CHECK(read_stream(srv, s, 1000) == 0 && stream_verify(s) == 0);

	/* A listed file that is gone fails the read, loudly. */
	char path[400];

	snprintf(path, sizeof(path), "%s/1/%.*s", TOPICS, (int) s->files[0].name_len,
	         rr_snapshot_file_name(s, 0));
	CHECK(rr_file_unlink(path) == RR_OK);
	CHECK(rr_snapshot_read(srv, s, s->files[0].stream_off + 100, g_chunk, 64, &len, &last) ==
	      RR_ERR_CORRUPT);

	rr_snapshot_release(srv, RR_GROUP_DEFAULT_ID);
	rr_snapshot_release(srv, RR_GROUP_DEFAULT_ID);
	rr_server_destroy(srv);
	return 0;
}

/* 1 when both partitions have lost their oldest file, else 0. */
static int segments_cut(void)
{
	for (uint32_t p = 0; p < 2; p++) {
		uint64_t *bases = NULL;
		size_t n = 0;

		CHECK(rr_segment_list(SNAP_DIR, p, &bases, &n) == RR_OK && n > 0);

		uint64_t first = bases[0];

		rr_free(bases);

		if (first == 0) {
			return 0;
		}
	}

	return 1;
}

/* Print the segment files of each partition, for a cut that did not come. */
static void print_segments(void)
{
	for (uint32_t p = 0; p < 2; p++) {
		uint64_t *bases = NULL;
		size_t n = 0;

		if (rr_segment_list(SNAP_DIR, p, &bases, &n) == RR_OK) {
			fprintf(stderr, "partition %u: %zu files, first base %llu\n", (unsigned) p, n,
			        n > 0 ? (unsigned long long) bases[0] : 0ull);
			rr_free(bases);
		}
	}
}

#ifdef RR_TEST_HOOKS
#define DROP_TOPIC SNAP_TOPIC "-old"

static uint8_t g_before[sizeof(g_stream)];

/*
 * A snapshot below a drop that stopped at halt (1 before the rename, 2 after it) still reads the
 * dropped topic, and the topic whose name it extends from its own folder.
 */
static int snap_after_drop(uint32_t halt)
{
	static rr_config_t cfg;
	static rr_snapshot_t built;
	rr_server_t *srv = NULL;
	const rr_snapshot_t *s = NULL;
	rr_server_topic_spec_t spec = {0};
	rr_path_kind_t kind = RR_PATH_OTHER;
	uint32_t id = 0;
	uint32_t old = 0;
	uint64_t index = 0;

	CHECK(snap_server(&cfg, false, &srv, &id, 0) == 0);
	spec.name = DROP_TOPIC;
	spec.partition_count = 2;
	spec.segment_bytes = 1024;
	CHECK(rr_server_topic_create(srv, &spec, &old, &index) == RR_OK);
	CHECK(run_topic(srv, index, old) == 0);

	for (uint8_t k = 1; k <= 40; k++) {
		CHECK(commit_to_topic(srv, old, k, k) == 0);
	}

	CHECK(tick_checkpoint(srv, 300) == 0);
	CHECK(rr_snapshot_acquire(srv, RR_GROUP_DEFAULT_ID, &s) == RR_OK);
	CHECK(read_stream(srv, s, 1000) == 0 && stream_verify(s) == 0);

	uint64_t len = s->stream_len;
	uint64_t below = s->index;

	memcpy(g_before, g_stream, (size_t) len);
	rr_server_test_drop_halt(srv, halt);
	CHECK(rr_server_topic_drop(srv, DROP_TOPIC, &index) == RR_OK);
	CHECK(run_topic(srv, index, old) == 0 && tick_for(srv, 200) == 0);
	CHECK(rr_server_snapshot_index(srv, RR_GROUP_DEFAULT_ID) == below);
	CHECK((rr_path_kind(TOPICS "/1/" DROP_TOPIC, &kind) == RR_OK) == (halt == 1));

	/* The manifest held across the drop, then one built after it. */
	CHECK(read_stream(srv, s, 1000) == 0 && memcmp(g_stream, g_before, (size_t) len) == 0);
	rr_snapshot_release(srv, RR_GROUP_DEFAULT_ID);
	CHECK(rr_snapshot_build(srv, RR_GROUP_DEFAULT_ID, &built) == RR_OK);
	CHECK(built.index == below && built.stream_len == len);
	CHECK(read_stream(srv, &built, 1000) == 0 && memcmp(g_stream, g_before, (size_t) len) == 0);
	rr_snapshot_free(&built);
	rr_server_destroy(srv);
	return 0;
}
#endif

static int test_snapshot_after_drop(void)
{
#ifdef RR_TEST_HOOKS
	CHECK(snap_after_drop(2) == 0);
	CHECK(snap_after_drop(1) == 0);
#endif
	return 0;
}

/* Retention does not delete a listed file while the manifest is held, and deletes it after. */
static int test_snapshot_pin(void)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	const rr_snapshot_t *s = NULL;
	uint32_t id = 0;

	CHECK(snap_server(&cfg, false, &srv, &id, 1000) == 0);
	CHECK(rr_snapshot_acquire(srv, RR_GROUP_DEFAULT_ID, &s) == RR_OK && s->file_count > 2);

	/* The commit time moves on, so the old files are past retention. */
	CHECK(tick_for(srv, 2100) == 0);
	CHECK(commit_to_topic(srv, id, 100, 100) == 0);
	CHECK(tick_for(srv, 3000) == 0);

	for (size_t i = 0; i < s->file_count; i++) {
		char path[400];

		snprintf(path, sizeof(path), "%s/1/%.*s", TOPICS, (int) s->files[i].name_len,
		         rr_snapshot_file_name(s, i));
		CHECK(size_of_file(path) != UINT64_MAX);
	}

	CHECK(read_stream(srv, s, 1000) == 0 && stream_verify(s) == 0);
	CHECK(!segments_cut());
	rr_snapshot_release(srv, RR_GROUP_DEFAULT_ID);

	/* The cut waits for the next retention check, then for its entry to apply. */
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (!segments_cut()) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK);

		if (now - start >= rrt_ms(10000) * 1000u) {
			print_segments();
			CHECK(segments_cut());
		}
	}

	rr_server_destroy(srv);
	return 0;
}

#define STAGE_EXT "stg"
#define STAGE_ROOT ROOT "/groups/1/snapshot-stage"

static bool contains(const uint8_t *hay, size_t hay_len, const uint8_t *needle, size_t n)
{
	for (size_t i = 0; i + n <= hay_len; i++) {
		if (memcmp(hay + i, needle, n) == 0) {
			return true;
		}
	}

	return false;
}

static int slurp(const char *path, uint8_t *buf, size_t cap, size_t *len)
{
	rr_file_t f;

	CHECK(rr_file_open(path, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_pread(&f, buf, cap, 0, len) == RR_OK && *len > 0);
	rr_file_close(&f);
	return 0;
}

static rr_status_t count_entry(const char *name, void *ctx)
{
	(void) name;
	(*(size_t *) ctx)++;
	return RR_OK;
}

static size_t stage_dirs(void)
{
	size_t n = 0;

	return rr_dir_list(STAGE_ROOT, count_entry, &n) == RR_OK ? n : 0;
}

static size_t staged_count(const rr_snapshot_t *s)
{
	size_t n = 0;

	for (size_t i = 0; i < s->file_count; i++) {
		n += (s->files[i].flags & RR_SNAPSHOT_FILE_STAGED) != 0 ? 1u : 0u;
	}

	return n;
}

static bool has_staged(const rr_snapshot_t *s, const char *name)
{
	for (size_t i = 0; i < s->file_count; i++) {
		if ((s->files[i].flags & RR_SNAPSHOT_FILE_STAGED) != 0 &&
		    s->files[i].name_len == strlen(name) &&
		    memcmp(rr_snapshot_file_name(s, i), name, s->files[i].name_len) == 0) {
			return true;
		}
	}

	return false;
}

/* The snapshot carries the extension files as they were at the checkpoint, not as they are now. */
static int test_snapshot_stage(void)
{
	static rr_config_t cfg;
	static uint8_t old_blob[512];
	static uint8_t old_glob[512];
	rr_server_t *srv = NULL;
	const rr_snapshot_t *s = NULL;
	char blob_name[128];
	char stage_path[256];
	uint32_t id = 0;
	uint64_t first = 0;
	size_t old_blob_len = 0;
	size_t old_glob_len = 0;
	size_t n = 0;
	bool last = false;
	rr_path_kind_t kind;

	CHECK(snap_server(&cfg, false, &srv, &id, 0) == 0);

	/* No extension files: nothing is staged and the manifest lists none. */
	first = rr_server_snapshot_index(srv, RR_GROUP_DEFAULT_ID);
	snprintf(stage_path, sizeof(stage_path), "%s/%llu", STAGE_ROOT, (unsigned long long) first);
	CHECK(rr_path_kind(stage_path, &kind) == RR_ERR_NOT_FOUND);
	CHECK(rr_snapshot_acquire(srv, RR_GROUP_DEFAULT_ID, &s) == RR_OK && staged_count(s) == 0);
	rr_snapshot_release(srv, RR_GROUP_DEFAULT_ID);

	CHECK(rr_extblob_write(ROOT "/groups/1", id, STAGE_EXT, NULL, (const uint8_t *) "one-blob",
	                       8) == RR_OK);
	CHECK(rr_extfile_write(ROOT "/groups/1", STAGE_EXT, "f1", 1, NULL,
	                       (const uint8_t *) "alpha-file", 10) == RR_OK);
	CHECK(rr_dir_create_all(ROOT "/groups/1/extensions/" STAGE_EXT "/local") == RR_OK);
	CHECK(write_at(ROOT "/groups/1/extensions/" STAGE_EXT "/local/x", "local-bytes", 11, 0) == 0);
	CHECK(commit_to_topic(srv, id, 100, 100) == 0 && tick_checkpoint(srv, 300) == 0);
	CHECK(rr_server_snapshot_index(srv, RR_GROUP_DEFAULT_ID) ==
	      rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID));

	snprintf(blob_name, sizeof(blob_name), "extensions/" STAGE_EXT "/topics/%u/state.ext",
	         (unsigned) id);
	CHECK(rr_snapshot_acquire(srv, RR_GROUP_DEFAULT_ID, &s) == RR_OK);
	CHECK(staged_count(s) == 2 && has_staged(s, blob_name) &&
	      has_staged(s, "extensions/" STAGE_EXT "/global/f1"));

	snprintf(stage_path, sizeof(stage_path), "%s/%llu/%s", STAGE_ROOT,
	         (unsigned long long) s->index, blob_name);
	CHECK(slurp(stage_path, old_blob, sizeof(old_blob), &old_blob_len) == 0);
	snprintf(stage_path, sizeof(stage_path), "%s/%llu/extensions/" STAGE_EXT "/global/f1",
	         STAGE_ROOT, (unsigned long long) s->index);
	CHECK(slurp(stage_path, old_glob, sizeof(old_glob), &old_glob_len) == 0);

	/* The files change after the checkpoint: the stream still has the old bytes. */
	CHECK(rr_extblob_write(ROOT "/groups/1", id, STAGE_EXT, NULL, (const uint8_t *) "two-blob-new",
	                       12) == RR_OK);
	CHECK(rr_extfile_write(ROOT "/groups/1", STAGE_EXT, "f1", 2, NULL,
	                       (const uint8_t *) "beta-file-new", 13) == RR_OK);
	CHECK(read_stream(srv, s, 1000) == 0 && stream_verify(s) == 0);
	CHECK(contains(g_stream, (size_t) s->stream_len, old_blob, old_blob_len));
	CHECK(contains(g_stream, (size_t) s->stream_len, old_glob, old_glob_len));
	CHECK(!contains(g_stream, (size_t) s->stream_len, (const uint8_t *) "two-blob-new", 12));
	CHECK(!contains(g_stream, (size_t) s->stream_len, (const uint8_t *) "beta-file-new", 13));
	CHECK(!contains(g_stream, (size_t) s->stream_len, (const uint8_t *) "local-bytes", 11));

	/* A later checkpoint stages the new files, and the held manifest keeps its own stage. */
	CHECK(commit_to_topic(srv, id, 101, 101) == 0 && tick_checkpoint(srv, 300) == 0);
	CHECK(rr_server_snapshot_index(srv, RR_GROUP_DEFAULT_ID) > s->index);
	CHECK(stage_dirs() == 2);
	CHECK(read_stream(srv, s, 777) == 0 && stream_verify(s) == 0);
	CHECK(contains(g_stream, (size_t) s->stream_len, old_blob, old_blob_len));

	/* A manifest at the new index has the new bytes, and the old stage goes with the release. */
	CHECK(rr_snapshot_acquire(srv, RR_GROUP_DEFAULT_ID, &s) == RR_OK &&
	      s->index == rr_server_snapshot_index(srv, RR_GROUP_DEFAULT_ID));
	CHECK(stage_dirs() == 1);
	CHECK(read_stream(srv, s, 4096) == 0 && stream_verify(s) == 0);
	CHECK(!contains(g_stream, (size_t) s->stream_len, old_blob, old_blob_len));
	CHECK(contains(g_stream, (size_t) s->stream_len, (const uint8_t *) "two-blob-new", 12));
	CHECK(contains(g_stream, (size_t) s->stream_len, (const uint8_t *) "beta-file-new", 13));

	/* A staged file that is gone fails the read, loudly. */
	snprintf(stage_path, sizeof(stage_path), "%s/%llu/%s", STAGE_ROOT,
	         (unsigned long long) s->index, blob_name);
	CHECK(rr_file_unlink(stage_path) == RR_OK);
	CHECK(rr_snapshot_read(srv, s, 0, g_stream, sizeof(g_stream), &n, &last) == RR_ERR_CORRUPT);

	rr_snapshot_release(srv, RR_GROUP_DEFAULT_ID);
	rr_server_destroy(srv);
	return 0;
}

static const rr_snapshot_file_t *find_staged(const rr_snapshot_t *s, const char *name)
{
	for (size_t i = 0; i < s->file_count; i++) {
		if ((s->files[i].flags & RR_SNAPSHOT_FILE_STAGED) != 0 &&
		    s->files[i].name_len == strlen(name) &&
		    memcmp(rr_snapshot_file_name(s, i), name, s->files[i].name_len) == 0) {
			return &s->files[i];
		}
	}

	return NULL;
}

/* A sealed staged file carries the key that opens it: a node with another KEK can wrap it again. */
static int test_snapshot_stage_sealed(void)
{
	static rr_config_t cfg;
	static uint8_t raw[512];
	rr_server_t *srv = NULL;
	const rr_snapshot_t *s = NULL;
	const rr_snapshot_file_t *f = NULL;
	uint8_t kek[RR_KEY_BYTES];
	uint8_t plain[16];
	uint32_t id = 0;
	size_t n = 0;
	char path[256];
	char blob_name[128];

	CHECK(snap_server(&cfg, true, &srv, &id, 0) == 0);
	CHECK(rr_crypto_load_kek(KEK, kek) == RR_OK);
	CHECK(rr_extblob_write(ROOT "/groups/1", id, STAGE_EXT, kek, (const uint8_t *) "one-blob", 8) ==
	      RR_OK);
	CHECK(rr_extfile_write(ROOT "/groups/1", STAGE_EXT, "f1", 1, kek,
	                       (const uint8_t *) "alpha-file", 10) == RR_OK);
	CHECK(rr_extfile_write(ROOT "/groups/1", STAGE_EXT, "f2", 1, NULL, (const uint8_t *) "plain",
	                       5) == RR_OK);
	CHECK(commit_to_topic(srv, id, 100, 100) == 0 && tick_checkpoint(srv, 300) == 0);
	CHECK(rr_snapshot_acquire(srv, RR_GROUP_DEFAULT_ID, &s) == RR_OK && staged_count(s) == 3);

	/* A sealed file has both flags and the key; a plain file has the staged flag only. */
	snprintf(blob_name, sizeof(blob_name), "extensions/" STAGE_EXT "/topics/%u/state.ext",
	         (unsigned) id);
	f = find_staged(s, blob_name);
	CHECK(f != NULL && f->flags == (RR_SNAPSHOT_FILE_STAGED | RR_SNAPSHOT_FILE_ENCRYPTED));
	f = find_staged(s, "extensions/" STAGE_EXT "/global/f1");
	CHECK(f != NULL && f->flags == (RR_SNAPSHOT_FILE_STAGED | RR_SNAPSHOT_FILE_ENCRYPTED));
	f = find_staged(s, "extensions/" STAGE_EXT "/global/f2");
	CHECK(f != NULL && f->flags == RR_SNAPSHOT_FILE_STAGED);

	/* The key opens the data: wrapped key, nonce, ciphertext, tag, after the head and the name. */
	f = find_staged(s, blob_name);
	snprintf(path, sizeof(path), "%s/%llu/%s", STAGE_ROOT, (unsigned long long) s->index,
	         blob_name);
	CHECK(slurp(path, raw, sizeof(raw), &n) == 0);

	{
		const size_t head = 20u + strlen(STAGE_EXT);
		const uint8_t *nonce = raw + head + 4u + RR_WRAPPED_KEY_BYTES;
		const uint8_t *cipher = nonce + RR_AEAD_NONCE_BYTES;
		rr_aead_t *aead = NULL;

		CHECK(n == head + 4u + RR_SEALED_OVERHEAD + 8u + 4u);
		CHECK(rr_aead_create(f->dek, &aead) == RR_OK);
		CHECK(rr_aead_open(aead, nonce, raw, head, cipher, 8, cipher + 8, plain) == RR_OK);
		CHECK(memcmp(plain, "one-blob", 8) == 0);
		rr_aead_destroy(aead);
	}

	rr_snapshot_release(srv, RR_GROUP_DEFAULT_ID);
	rr_server_destroy(srv);
	return 0;
}

#define RECV ROOT "/snapshot-in"
#define RECV_TOPICS TOPICS "/1/" RR_SNAPSHOT_TOPICS_STAGING

/* The bytes of the record that comes before the data of a file in the stream. */
static uint64_t rec_len(const rr_snapshot_file_t *f)
{
	return 2u + f->name_len + 8u + 1u +
	       ((f->flags & RR_SNAPSHOT_FILE_ENCRYPTED) != 0 ? RR_KEY_BYTES : 0u);
}

/* Feed the stream in chunks. *st is the status of the first feed that failed, else RR_OK. */
static void feed_all(rr_snapshot_recv_t *r, const uint8_t *buf, size_t len, size_t chunk,
                     rr_status_t *st)
{
	*st = RR_OK;

	while (*st == RR_OK && rr_snapshot_recv_next_offset(r) < len) {
		size_t off = (size_t) rr_snapshot_recv_next_offset(r);
		size_t n = len - off < chunk ? len - off : chunk;

		*st = rr_snapshot_recv_feed(r, off, buf + off, n, off + n == len);
	}
}

/* The leader file and the staged copy: same bytes, except a header that has the new key. */
static int same_file(const char *src, const char *dst, uint64_t len, const uint8_t *dek,
                     const uint8_t *joiner_kek)
{
	static uint8_t a[1u << 16];
	static uint8_t b[1u << 16];
	size_t na = 0;
	size_t nb = 0;
	rr_file_t fa;
	rr_file_t fb;

	CHECK(len <= sizeof(a) - 1u);
	CHECK(rr_file_open(src, RR_FILE_READ, &fa) == RR_OK &&
	      rr_file_open(dst, RR_FILE_READ, &fb) == RR_OK);
	CHECK(rr_file_pread(&fa, a, (size_t) len, 0, &na) == RR_OK && na == len);
	CHECK(rr_file_pread(&fb, b, (size_t) len + 1u, 0, &nb) == RR_OK && nb == len);
	rr_file_close(&fa);
	rr_file_close(&fb);

	if (dek == NULL) {
		CHECK(memcmp(a, b, (size_t) len) == 0);
		return 0;
	}

	rr_file_header_t ha;
	rr_file_header_t hb;
	uint8_t key[RR_KEY_BYTES];

	CHECK(memcmp(a + RR_FILE_HEADER_BYTES, b + RR_FILE_HEADER_BYTES,
	             (size_t) len - RR_FILE_HEADER_BYTES) == 0);
	CHECK(rr_file_header_decode(a, &ha) == RR_OK && rr_file_header_decode(b, &hb) == RR_OK);
	CHECK(ha.topic_id == hb.topic_id && ha.base_offset == hb.base_offset && ha.flags == hb.flags);
	CHECK(memcmp(ha.wrapped_dek, hb.wrapped_dek, sizeof(ha.wrapped_dek)) != 0);
	CHECK(rr_crypto_unwrap_key(joiner_kek, hb.wrapped_dek, key) == RR_OK &&
	      memcmp(key, dek, RR_KEY_BYTES) == 0);
	return 0;
}

static int check_received(const rr_snapshot_t *s, const uint8_t *joiner_kek)
{
	static uint8_t meta[1u << 16];
	size_t n = 0;
	rr_file_t f;
	char src[400];
	char dst[400];

	CHECK(rr_file_open(RECV "/meta.mta", RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_pread(&f, meta, sizeof(meta), 0, &n) == RR_OK && n == s->meta_len);
	rr_file_close(&f);
	CHECK(memcmp(meta, s->meta, n) == 0);

	for (size_t i = 0; i < s->file_count; i++) {
		const rr_snapshot_file_t *sf = &s->files[i];
		bool enc = (sf->flags & RR_SNAPSHOT_FILE_ENCRYPTED) != 0;

		if ((sf->flags & RR_SNAPSHOT_FILE_STAGED) != 0) {
			snprintf(src, sizeof(src), "%s/%llu/%.*s", STAGE_ROOT, (unsigned long long) s->index,
			         (int) sf->name_len, rr_snapshot_file_name(s, i));
			snprintf(dst, sizeof(dst), "%s/%.*s", RECV, (int) sf->name_len,
			         rr_snapshot_file_name(s, i));

			if (!enc) {
				CHECK(same_file(src, dst, sf->length, NULL, NULL) == 0);
			}

			continue;
		}

		snprintf(src, sizeof(src), "%s/1/%.*s", TOPICS, (int) sf->name_len,
		         rr_snapshot_file_name(s, i));
		snprintf(dst, sizeof(dst), "%s/topics/%.*s", RECV, (int) sf->name_len,
		         rr_snapshot_file_name(s, i));
		CHECK(same_file(src, dst, sf->length, enc ? sf->dek : NULL, joiner_kek) == 0);
	}

	return 0;
}

/* Feed a changed copy of the stream: it must fail with want and stay failed. */
static int refused(const uint8_t *bad, size_t len, const uint8_t *kek, rr_status_t want)
{
	rr_snapshot_recv_t *r = NULL;
	rr_status_t st = RR_OK;

	CHECK(rr_snapshot_recv_open(RECV, NULL, 1, kek, &r) == RR_OK);
	feed_all(r, bad, len, 4096, &st);
	CHECK(st == want && !rr_snapshot_recv_done(r));
	CHECK(rr_snapshot_recv_feed(r, rr_snapshot_recv_next_offset(r), bad, 1, false) == want);
	rr_snapshot_recv_close(r);
	return 0;
}

static int flip_byte(const char *path, uint64_t off)
{
	rr_file_t f;
	uint8_t b = 0;
	size_t n = 0;

	CHECK(rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE, &f) == RR_OK);
	CHECK(rr_file_pread(&f, &b, 1, off, &n) == RR_OK && n == 1);
	b ^= 0x01;
	CHECK(rr_file_pwrite(&f, &b, 1, off) == RR_OK);
	rr_file_close(&f);
	return 0;
}

static int put_file(const char *path, const uint8_t *buf, size_t len)
{
	rr_file_t f;

	(void) rr_file_unlink(path);
	CHECK(rr_file_open(path, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, buf, len, 0) == RR_OK);
	rr_file_close(&f);
	return 0;
}

/* The finished folder passes; a damaged block, a missing file or the wrong key does not. */
static int verify_cases(const rr_snapshot_t *s, const rr_meta_t *meta, const uint8_t *jk)
{
	char path[400];
	uint8_t other[RR_KEY_BYTES];
	const rr_snapshot_file_t *f0 = &s->files[0];

	CHECK((f0->flags & RR_SNAPSHOT_FILE_STAGED) == 0);
	CHECK(rr_snapshot_verify(RECV "/topics", meta, jk) == RR_OK);
	snprintf(path, sizeof(path), "%s/topics/%.*s", RECV, (int) f0->name_len,
	         rr_snapshot_file_name(s, 0));

	if (jk != NULL) {
		CHECK(rr_crypto_random(other, sizeof(other)) == RR_OK);
		CHECK(rr_snapshot_verify(RECV "/topics", meta, NULL) == RR_ERR_INVALID);
		CHECK(rr_snapshot_verify(RECV "/topics", meta, other) == RR_ERR_CRYPTO);
	}

	CHECK(flip_byte(path, RR_FILE_HEADER_BYTES + RR_BLOCK_HEADER_BYTES + 5) == 0);
	CHECK(rr_snapshot_verify(RECV "/topics", meta, jk) == RR_ERR_CORRUPT);
	CHECK(flip_byte(path, RR_FILE_HEADER_BYTES + RR_BLOCK_HEADER_BYTES + 5) == 0);
	CHECK(rr_snapshot_verify(RECV "/topics", meta, jk) == RR_OK);

	/* The checkpoint says more offsets, or another length for the open file, than the files hold.
	 */
	{
		rr_meta_topic_t *t = &meta->topics[0];

		t->next_offsets[0]++;
		CHECK(rr_snapshot_verify(RECV "/topics", meta, jk) == RR_ERR_CORRUPT);
		t->next_offsets[0]--;
		CHECK(t->active_bytes != NULL && t->active_bytes[1] != 0);
		t->active_bytes[1]++;
		CHECK(rr_snapshot_verify(RECV "/topics", meta, jk) == RR_ERR_CORRUPT);
		t->active_bytes[1]--;
		CHECK(rr_snapshot_verify(RECV "/topics", meta, jk) == RR_OK);
	}

	/* A file in the middle gone is a gap; a file that is a copy of another has the wrong offsets.
	 */
	{
		static uint8_t one[2048];
		static uint8_t two[2048];
		char p1[400];
		char p2[400];
		size_t n1 = 0;
		size_t n2 = 0;

		CHECK(s->files[2].name_len == s->files[1].name_len);
		snprintf(p1, sizeof(p1), "%s/topics/%.*s", RECV, (int) s->files[1].name_len,
		         rr_snapshot_file_name(s, 1));
		snprintf(p2, sizeof(p2), "%s/topics/%.*s", RECV, (int) s->files[2].name_len,
		         rr_snapshot_file_name(s, 2));
		CHECK(slurp(p1, one, sizeof(one), &n1) == 0 && slurp(p2, two, sizeof(two), &n2) == 0);

		CHECK(rr_file_unlink(p1) == RR_OK);
		CHECK(rr_snapshot_verify(RECV "/topics", meta, jk) == RR_ERR_CORRUPT);
		CHECK(put_file(p1, one, n1) == 0 && rr_snapshot_verify(RECV "/topics", meta, jk) == RR_OK);

		CHECK(put_file(p2, one, n1) == 0);
		CHECK(rr_snapshot_verify(RECV "/topics", meta, jk) == RR_ERR_CORRUPT);
		CHECK(put_file(p2, two, n2) == 0 && rr_snapshot_verify(RECV "/topics", meta, jk) == RR_OK);
	}

	/* The first file gone looks like retention and is fine; the newest file gone is not. */
	CHECK(rr_file_unlink(path) == RR_OK);
	CHECK(rr_snapshot_verify(RECV "/topics", meta, jk) == RR_OK);

	for (size_t i = s->file_count; i-- > 0;) {
		if ((s->files[i].flags & RR_SNAPSHOT_FILE_STAGED) == 0) {
			snprintf(path, sizeof(path), "%s/topics/%.*s", RECV, (int) s->files[i].name_len,
			         rr_snapshot_file_name(s, i));
			break;
		}
	}

	CHECK(rr_file_unlink(path) == RR_OK);
	CHECK(rr_snapshot_verify(RECV "/topics", meta, jk) == RR_ERR_CORRUPT);

	/* A partition with no file at all is refused, even when the checkpoint says it is empty. */
	snprintf(path, sizeof(path), "%s/topics/%.*s", RECV, (int) s->files[4].name_len,
	         rr_snapshot_file_name(s, 4));
	CHECK(rr_file_unlink(path) == RR_OK);
	meta->topics[0].next_offsets[1] = 0;
	meta->topics[0].active_bytes[1] = 0;
	CHECK(rr_snapshot_verify(RECV "/topics", meta, jk) == RR_ERR_CORRUPT);
	return 0;
}

/*
 * A file write that fails, as on a full disk (a limit on the file size makes the write fail): the
 * receiver fails with the disk status and stays failed, and a new receiver takes the same stream.
 */
static int disk_full_case(const rr_snapshot_t *s, const uint8_t *stream, size_t len,
                          const uint8_t *jk)
{
	struct rlimit old;
	struct rlimit lim;
	rr_snapshot_recv_t *r = NULL;
	rr_status_t st = RR_OK;
	void (*old_sig)(int) = signal(SIGXFSZ, SIG_IGN);

	CHECK(s->files[0].length > s->meta_len);
	CHECK(getrlimit(RLIMIT_FSIZE, &old) == 0);
	lim = old;
	lim.rlim_cur = (rlim_t) s->files[0].length - 1u;
	CHECK(setrlimit(RLIMIT_FSIZE, &lim) == 0);

	CHECK(rr_snapshot_recv_open(RECV, NULL, 1, jk, &r) == RR_OK);
	feed_all(r, stream, len, 4096, &st);

	int failed = (st == RR_ERR_IO || st == RR_ERR_NOSPACE) && !rr_snapshot_recv_done(r) &&
	             rr_snapshot_recv_feed(r, rr_snapshot_recv_next_offset(r), stream, 1, false) == st;

	rr_snapshot_recv_close(r);
	CHECK(setrlimit(RLIMIT_FSIZE, &old) == 0);
	(void) signal(SIGXFSZ, old_sig);
	CHECK(failed);

	CHECK(rr_snapshot_recv_open(RECV, NULL, 1, jk, &r) == RR_OK);
	feed_all(r, stream, len, 4096, &st);
	CHECK(st == RR_OK && rr_snapshot_recv_done(r) && check_received(s, jk) == 0);
	rr_snapshot_recv_close(r);
	return 0;
}

/* The segment files go to the topics folder that the caller names, and only there. */
static int recv_topics_cases(const rr_snapshot_t *s, const uint8_t *stream, size_t len,
                             const uint8_t *jk)
{
	static char deep[RR_SNAPSHOT_RECV_TOPICS_MAX + 2u];
	char path[400];
	rr_snapshot_recv_t *r = NULL;
	rr_status_t st = RR_OK;
	rr_path_kind_t kind;
	const rr_snapshot_file_t *f0 = &s->files[0];

	CHECK((f0->flags & RR_SNAPSHOT_FILE_STAGED) == 0);

	/* A receive that is cut leaves files: the next one starts from empty folders. */
	CHECK(rr_snapshot_recv_open(RECV, ROOT "/in", 1, jk, &r) == RR_OK);
	CHECK(rr_snapshot_recv_feed(r, 0, stream, len / 2u, false) == RR_OK);
	CHECK(!rr_snapshot_recv_done(r));
	rr_snapshot_recv_close(r);
	CHECK(rr_dir_create_all(ROOT "/in/old/00000") == RR_OK);
	CHECK(put_file(ROOT "/in/old/00000/stale.prt", stream, 16) == 0);
	CHECK(put_file(RECV "/stale", stream, 16) == 0);

	CHECK(rr_snapshot_recv_open(RECV, ROOT "/in", 1, jk, &r) == RR_OK);
	CHECK(rr_path_kind(ROOT "/in", &kind) == RR_OK && kind == RR_PATH_DIR);
	CHECK(rr_path_kind(ROOT "/in/old", &kind) == RR_ERR_NOT_FOUND);
	CHECK(rr_path_kind(RECV "/stale", &kind) == RR_ERR_NOT_FOUND);
	feed_all(r, stream, len, 4096, &st);
	CHECK(st == RR_OK && rr_snapshot_recv_done(r));
	snprintf(path, sizeof(path), ROOT "/in/%.*s", (int) f0->name_len, rr_snapshot_file_name(s, 0));
	CHECK(rr_path_kind(path, &kind) == RR_OK && kind == RR_PATH_FILE);
	CHECK(rr_path_kind(RECV "/topics", &kind) == RR_ERR_NOT_FOUND);
	CHECK(rr_path_kind(RECV "/meta.mta", &kind) == RR_OK);
	CHECK(rr_snapshot_verify(ROOT "/in", rr_snapshot_recv_meta(r), jk) == RR_OK);
	CHECK(rr_snapshot_verify(RECV "/topics", rr_snapshot_recv_meta(r), jk) != RR_OK);
	rr_snapshot_recv_close(r);
	rr_snapshot_recv_wipe(ROOT "/in");

	/* The longest topics folder of a node is longer than a staging folder may be. */
	size_t n = (size_t) snprintf(deep, sizeof(deep), ROOT "/deep");

	while (n < RR_SNAPSHOT_RECV_TOPICS_MAX) {
		size_t part =
		    RR_SNAPSHOT_RECV_TOPICS_MAX - n < 101u ? RR_SNAPSHOT_RECV_TOPICS_MAX - n : 101u;

		deep[n] = '/';
		memset(deep + n + 1u, 'd', part - 1u);
		n += part;
	}

	deep[n] = '\0';
	CHECK(strlen(deep) == RR_SNAPSHOT_RECV_TOPICS_MAX);
	CHECK(rr_snapshot_recv_open(RECV, deep, 1, jk, &r) == RR_OK);
	CHECK(rr_path_kind(deep, &kind) == RR_OK && kind == RR_PATH_DIR);
	rr_snapshot_recv_close(r);
	deep[n] = 'd';
	deep[n + 1u] = '\0';
	r = NULL;
	CHECK(rr_snapshot_recv_open(RECV, deep, 1, jk, &r) == RR_ERR_INVALID && r == NULL);
	CHECK(rr_snapshot_recv_open(RECV, "", 1, jk, &r) == RR_ERR_INVALID && r == NULL);
	rr_snapshot_recv_wipe(ROOT "/deep");
	return 0;
}

static int test_snapshot_recv(bool encrypted)
{
	static rr_config_t cfg;
	static uint8_t stream[1u << 20];
	static uint8_t bad[1u << 20];
	static const size_t chunks[] = {1u << 20, 1000, 7, 1};
	rr_server_t *srv = NULL;
	const rr_snapshot_t *s = NULL;
	rr_snapshot_recv_t *r = NULL;
	rr_status_t st = RR_OK;
	uint8_t leader_kek[RR_KEY_BYTES];
	uint8_t joiner_kek[RR_KEY_BYTES];
	const uint8_t *jk = encrypted ? joiner_kek : NULL;
	uint32_t id = 0;
	size_t len = 0;
	char blob_name[128];

	CHECK(snap_server(&cfg, encrypted, &srv, &id, 0) == 0);
	CHECK(rr_crypto_random(joiner_kek, sizeof(joiner_kek)) == RR_OK);

	if (encrypted) {
		CHECK(rr_crypto_load_kek(KEK, leader_kek) == RR_OK);
	}

	CHECK(rr_extblob_write(ROOT "/groups/1", id, STAGE_EXT, encrypted ? leader_kek : NULL,
	                       (const uint8_t *) "one-blob", 8) == RR_OK);
	CHECK(rr_extfile_write(ROOT "/groups/1", STAGE_EXT, "f1", 1, encrypted ? leader_kek : NULL,
	                       (const uint8_t *) "alpha-file", 10) == RR_OK);
	CHECK(rr_extfile_write(ROOT "/groups/1", STAGE_EXT, "f2", 1, NULL, (const uint8_t *) "plain",
	                       5) == RR_OK);
	CHECK(commit_to_topic(srv, id, 100, 100) == 0 && tick_checkpoint(srv, 300) == 0);
	CHECK(rr_snapshot_acquire(srv, RR_GROUP_DEFAULT_ID, &s) == RR_OK && staged_count(s) == 3);
	CHECK(read_stream(srv, s, 1u << 20) == 0 && stream_verify(s) == 0);
	len = (size_t) s->stream_len;
	CHECK(len < sizeof(stream));
	memcpy(stream, g_stream, len);
	snprintf(blob_name, sizeof(blob_name), "extensions/" STAGE_EXT "/topics/%u/state.ext",
	         (unsigned) id);

	/* The same result at every chunk size, with the keys wrapped under the key of the joiner. */
	for (size_t c = 0; c < sizeof(chunks) / sizeof(chunks[0]); c++) {
		uint8_t *got = NULL;
		size_t got_len = 0;
		uint32_t version = 0;

		CHECK(rr_snapshot_recv_open(RECV, NULL, 1, jk, &r) == RR_OK);
		feed_all(r, stream, len, chunks[c], &st);
		CHECK(st == RR_OK && rr_snapshot_recv_done(r));
		CHECK(rr_snapshot_recv_index(r) == s->index && rr_snapshot_recv_term(r) == s->term);
		CHECK(rr_snapshot_recv_meta(r) != NULL &&
		      rr_snapshot_recv_meta(r)->applied_index == s->index);
		CHECK(check_received(s, jk) == 0);

		if (c == 0) {
			CHECK(verify_cases(s, rr_snapshot_recv_meta(r), jk) == 0);
		}

		if (encrypted) {
			CHECK(rr_extblob_read(RECV, id, STAGE_EXT, joiner_kek, &got, &got_len) == RR_OK &&
			      got_len == 8 && memcmp(got, "one-blob", 8) == 0);
			rr_free(got);
			CHECK(rr_extfile_read(RECV, STAGE_EXT, "f1", &version, joiner_kek, &got, &got_len) ==
			          RR_OK &&
			      got_len == 10 && memcmp(got, "alpha-file", 10) == 0);
			rr_free(got);
			CHECK(rr_extblob_read(RECV, id, STAGE_EXT, leader_kek, &got, &got_len) ==
			      RR_ERR_CRYPTO);
		}

		CHECK(rr_extfile_read(RECV, STAGE_EXT, "f2", &version, NULL, &got, &got_len) == RR_OK &&
		      got_len == 5);
		rr_free(got);

		/* A feed after the end. */
		CHECK(rr_snapshot_recv_feed(r, len, stream, 1, true) == RR_ERR_CORRUPT);
		rr_snapshot_recv_close(r);
	}

	/* A chunk at the wrong offset changes nothing: the next offset says where to go on. */
	CHECK(rr_snapshot_recv_open(RECV, NULL, 1, jk, &r) == RR_OK);
	CHECK(rr_snapshot_recv_feed(r, 0, stream, 100, false) == RR_OK);
	CHECK(rr_snapshot_recv_feed(r, 90, stream + 90, 50, false) == RR_ERR_CONFLICT);
	CHECK(rr_snapshot_recv_feed(r, 200, stream + 200, 50, false) == RR_ERR_CONFLICT);
	CHECK(rr_snapshot_recv_next_offset(r) == 100);
	feed_all(r, stream, len, 333, &st);
	CHECK(st == RR_OK && rr_snapshot_recv_done(r) && check_received(s, jk) == 0);
	rr_snapshot_recv_close(r);

	/* A stream that is cut short is not done, and a last chunk before the end is refused. */
	CHECK(rr_snapshot_recv_open(RECV, NULL, 1, jk, &r) == RR_OK);
	CHECK(rr_snapshot_recv_feed(r, 0, stream, len - 1, false) == RR_OK &&
	      !rr_snapshot_recv_done(r));
	CHECK(rr_snapshot_recv_feed(r, len - 1, stream + len - 1, 1, true) == RR_OK &&
	      rr_snapshot_recv_done(r));
	rr_snapshot_recv_close(r);
	CHECK(rr_snapshot_recv_open(RECV, NULL, 1, jk, &r) == RR_OK);
	CHECK(rr_snapshot_recv_feed(r, 0, stream, len / 2, true) == RR_ERR_CORRUPT);
	CHECK(rr_snapshot_recv_feed(r, len / 2, stream + len / 2, 1, false) == RR_ERR_CORRUPT);
	rr_snapshot_recv_close(r);

	/* Another group, and every byte of the head changed: each is refused and stays refused. */
	CHECK(rr_snapshot_recv_open(RECV, NULL, 2, jk, &r) == RR_OK);
	feed_all(r, stream, len, 4096, &st);
	CHECK(st == RR_ERR_INVALID);
	rr_snapshot_recv_close(r);

	for (size_t at = 0; at < RR_SNAPSHOT_HEAD_BYTES; at++) {
		memcpy(bad, stream, len);
		bad[at] ^= 0x01;
		CHECK(refused(bad, len, jk, RR_ERR_CORRUPT) == 0);
	}

	/* The first segment file: its path, a flag that does not exist, its header. */
	{
		const rr_snapshot_file_t *f0 = &s->files[0];

		CHECK((f0->flags & RR_SNAPSHOT_FILE_STAGED) == 0);

		memcpy(bad, stream, len);
		bad[f0->stream_off + 2u] ^= 0x01;
		CHECK(refused(bad, len, jk, RR_ERR_CORRUPT) == 0);

		memcpy(bad, stream, len);
		bad[f0->stream_off + 2u + f0->name_len - 6u] ^= 0x01;
		CHECK(refused(bad, len, jk, RR_ERR_CORRUPT) == 0);

		memcpy(bad, stream, len);
		bad[f0->stream_off + 2u + f0->name_len + 8u] |= 0x80;
		CHECK(refused(bad, len, jk, RR_ERR_CORRUPT) == 0);

		memcpy(bad, stream, len);
		bad[f0->stream_off + rec_len(f0) + 28u] ^= 0x01;
		CHECK(refused(bad, len, jk, RR_ERR_CORRUPT) == 0);

		/* A header with a good CRC that belongs to another topic, or to another base. */
		for (int k = 0; k < 2; k++) {
			uint8_t *hdr = bad + f0->stream_off + rec_len(f0);
			rr_file_header_t h;

			memcpy(bad, stream, len);
			CHECK(rr_file_header_decode(hdr, &h) == RR_OK);
			h.topic_id += k == 0 ? 1u : 0u;
			h.base_offset += k == 1 ? 1u : 0u;
			rr_file_header_encode(&h, hdr);
			CHECK(refused(bad, len, jk, RR_ERR_CORRUPT) == 0);
		}

		/* A header that says encrypted when the record and the topic say plain, and back. */
		memcpy(bad, stream, len);
		{
			uint8_t *hdr = bad + f0->stream_off + rec_len(f0);
			rr_file_header_t h;

			CHECK(rr_file_header_decode(hdr, &h) == RR_OK);
			h.flags ^= RR_FILE_FLAG_ENCRYPTED;
			rr_file_header_encode(&h, hdr);
			CHECK(refused(bad, len, jk, RR_ERR_CORRUPT) == 0);
		}
	}

	/* The count of files in the head: the limit is taken, one more is refused. */
	for (uint32_t k = 0; k < 2; k++) {
		memcpy(bad, stream, len);
		rr_put_le32(bad + 32, RR_SNAPSHOT_FILES_MAX + k);
		rr_put_le32(bad + 40, rr_crc32c(bad, 40));
		CHECK(rr_snapshot_recv_open(RECV, NULL, 1, jk, &r) == RR_OK);
		st = rr_snapshot_recv_feed(r, 0, bad, RR_SNAPSHOT_HEAD_BYTES, false);
		CHECK(st == (k == 0 ? RR_OK : RR_ERR_LIMIT));
		rr_snapshot_recv_close(r);
	}

	CHECK(disk_full_case(s, stream, len, jk) == 0);

	/* A path that is listed twice: file 1 gets the path of file 0. */
	CHECK(s->files[1].name_len == s->files[0].name_len &&
	      (s->files[1].flags & RR_SNAPSHOT_FILE_STAGED) == 0);
	memcpy(bad, stream, len);
	memcpy(bad + s->files[1].stream_off + 2u, bad + s->files[0].stream_off + 2u,
	       s->files[0].name_len);
	CHECK(refused(bad, len, jk, RR_ERR_CORRUPT) == 0);

	if (encrypted) {
		const rr_snapshot_file_t *bf = NULL;

		for (size_t i = 0; i < s->file_count; i++) {
			if ((s->files[i].flags & RR_SNAPSHOT_FILE_STAGED) != 0 &&
			    s->files[i].name_len == strlen(blob_name) &&
			    memcmp(rr_snapshot_file_name(s, i), blob_name, s->files[i].name_len) == 0) {
				bf = &s->files[i];
			}
		}

		CHECK(bf != NULL);

		/* A damaged byte in a sealed staged file: the CRC refuses it. */
		memcpy(bad, stream, len);
		bad[bf->stream_off + rec_len(bf) + bf->length - 6u] ^= 0x01;
		CHECK(refused(bad, len, jk, RR_ERR_CORRUPT) == 0);

		/* An encrypted file and no KEK on this node. */
		CHECK(refused(stream, len, NULL, RR_ERR_INVALID) == 0);
	}

	/* A plain staged file: a changed byte in its head or in its CRC is refused. */
	{
		const rr_snapshot_file_t *pf = NULL;

		for (size_t i = 0; i < s->file_count; i++) {
			const rr_snapshot_file_t *f = &s->files[i];

			if ((f->flags & RR_SNAPSHOT_FILE_STAGED) != 0 && f->name_len >= 9 &&
			    memcmp(rr_snapshot_file_name(s, i) + f->name_len - 9, "global/f2", 9) == 0) {
				pf = f;
			}
		}

		CHECK(pf != NULL && (pf->flags & RR_SNAPSHOT_FILE_ENCRYPTED) == 0 && pf->length > 16);

		for (size_t at = 0; at <= 16; at++) {
			memcpy(bad, stream, len);
			bad[pf->stream_off + rec_len(pf) + (at < 16 ? (uint64_t) at : pf->length - 1u)] ^= 0x01;
			CHECK(refused(bad, len, jk, RR_ERR_CORRUPT) == 0);
		}
	}

	/* The staged path: a byte of "extensions". */
	for (size_t i = 0; i < s->file_count; i++) {
		if ((s->files[i].flags & RR_SNAPSHOT_FILE_STAGED) != 0) {
			memcpy(bad, stream, len);
			bad[s->files[i].stream_off + 2u] ^= 0x01;
			CHECK(refused(bad, len, jk, RR_ERR_CORRUPT) == 0);
			break;
		}
	}

	CHECK(recv_topics_cases(s, stream, len, jk) == 0);
	rr_snapshot_recv_wipe(RECV);

	rr_path_kind_t kind;

	CHECK(rr_path_kind(RECV, &kind) == RR_ERR_NOT_FOUND);
	rr_snapshot_release(srv, RR_GROUP_DEFAULT_ID);
	rr_server_destroy(srv);
	return 0;
}

/* A node that holds nothing takes a snapshot from the stream, restarts, and goes on from index X.
 */
static int test_snapshot_swap(bool encrypted)
{
	static rr_config_t cfg;
	static uint8_t stream[1u << 20];
	rr_server_t *srv = NULL;
	const rr_snapshot_t *s = NULL;
	rr_snapshot_recv_t *r = NULL;
	rr_status_t st = RR_OK;
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	uint8_t kek[RR_KEY_BYTES];
	uint32_t id = 0;
	size_t len = 0;
	size_t count = 0;
	uint64_t x = 0;
	uint64_t term = 0;

	CHECK(snap_server(&cfg, encrypted, &srv, &id, 0) == 0);
	CHECK(rr_snapshot_acquire(srv, RR_GROUP_DEFAULT_ID, &s) == RR_OK &&
	      read_stream(srv, s, 1u << 20) == 0);
	len = (size_t) s->stream_len;
	memcpy(stream, g_stream, len);
	x = s->index;
	term = s->term;
	rr_snapshot_release(srv, RR_GROUP_DEFAULT_ID);
	rr_server_destroy(srv);

	/* The joiner: a new node with its own key, empty. */
	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, encrypted);

	if (encrypted) {
		CHECK(rr_crypto_create_kek(KEK) == RR_OK && rr_crypto_load_kek(KEK, kek) == RR_OK);
	}

	CHECK(rr_server_create(&cfg, &srv) == RR_OK && default_ready(srv) == 0);
	CHECK(rr_snapshot_recv_open(RECV, RECV_TOPICS, 1, encrypted ? kek : NULL, &r) == RR_OK);
	feed_all(r, stream, len, 4096, &st);
	CHECK(st == RR_OK && rr_snapshot_recv_done(r));
	CHECK(rr_snapshot_verify(RECV_TOPICS, rr_snapshot_recv_meta(r), encrypted ? kek : NULL) ==
	      RR_OK);
	rr_snapshot_recv_close(r);

	CHECK(rr_server_snapshot_install(srv, RR_GROUP_DEFAULT_ID, RECV, x, term, members,
	                                 RR_CONSENSUS_MEMBERS_MAX, &count) == RR_OK);
	CHECK(rr_server_checkpoint_index(srv, RR_GROUP_DEFAULT_ID) == x && count >= 1);

	rr_path_kind_t kind;

	CHECK(rr_path_kind(RECV, &kind) == RR_ERR_NOT_FOUND);
	CHECK(rr_path_kind(RECV_TOPICS, &kind) == RR_ERR_NOT_FOUND);
	CHECK(rr_path_kind(SNAP_DIR SEG_FILE, &kind) == RR_OK && kind == RR_PATH_FILE);
	CHECK(rr_path_kind(GROUP_DIR "/installing", &kind) == RR_ERR_NOT_FOUND);
	rr_server_destroy(srv);

	/* A restart finds the checkpoint at X and a log that starts at X + 1. */
	rr_txlog_config_t lc = {.dir = GROUP_DIR, .group_id = 1, .kek = encrypted ? kek : NULL};
	rr_txlog_t *log = NULL;

	CHECK(rr_txlog_open(&lc, &log) == RR_OK);
	CHECK(rr_txlog_first_index(log) == x + 1 && rr_txlog_base_term(log) == term);
	rr_txlog_close(log);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_checkpoint_index(srv, RR_GROUP_DEFAULT_ID) == x &&
	      rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID) >= x);
	CHECK(commit_to_topic(srv, id, 200, 200) == 0 && tick_for(srv, 300) == 0);
	CHECK(rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID) > x);
	rr_server_destroy(srv);

	/* A marker at start means a cut-short install: the node is wiped and starts empty. */
	{
		rr_file_t f;

		CHECK(rr_file_open(GROUP_DIR "/installing", RR_FILE_WRITE | RR_FILE_CREATE, &f) == RR_OK);
		rr_file_close(&f);
	}

	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_path_kind(GROUP_DIR "/installing", &kind) == RR_ERR_NOT_FOUND);
	CHECK(rr_path_kind(SNAP_DIR, &kind) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_checkpoint_index(srv, RR_GROUP_DEFAULT_ID) == 0 && default_ready(srv) == 0);

	/* Topic folders outside the topics staging folder of the group: refused, with no marker. */
	CHECK(rr_snapshot_recv_open(RECV, NULL, 1, encrypted ? kek : NULL, &r) == RR_OK);
	feed_all(r, stream, len, 4096, &st);
	CHECK(st == RR_OK && rr_snapshot_recv_done(r));
	rr_snapshot_recv_close(r);
	CHECK(rr_path_kind(RECV_TOPICS, &kind) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_snapshot_install(srv, RR_GROUP_DEFAULT_ID, RECV, x, term, members,
	                                 RR_CONSENSUS_MEMBERS_MAX, &count) == RR_ERR_CORRUPT);
	CHECK(rr_path_kind(GROUP_DIR "/installing", &kind) == RR_ERR_NOT_FOUND);
	CHECK(rr_path_kind(RECV "/meta.mta", &kind) == RR_OK);
	rr_server_destroy(srv);
	rr_snapshot_recv_wipe(RECV);

	return 0;
}

/* 0 when every function that works on a data group refuses the id or answers nothing for it. */
static int not_a_data_group(rr_server_t *srv, uint32_t no, uint32_t topic)
{
	static rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	static const uint8_t bytes[8] = {0};
	rr_txn_payload_t p = {0};
	rr_snapshot_t snap;
	const rr_snapshot_t *held = NULL;
	uint64_t index = 0;
	uint64_t value = 5;
	uint64_t session = 5;
	uint32_t generation = 5;
	uint32_t node = 5;
	size_t count = 5;

	CHECK(rr_server_commit(srv, no, &p, &index) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_commit_encoded(srv, no, 1, 1, 0, bytes, 0, &index) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_prepare_encoded(srv, no, "p", 1, 1, 0, bytes, 0, &index) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_decide(srv, no, true, 1, 1, 1, &index) == RR_ERR_NOT_FOUND && index == 0);

	rr_server_cursor_get(srv, no, topic, SUB, 0, &generation, &value);
	CHECK(generation == 0 && value == 0);
	CHECK(rr_server_cursor_ack(srv, no, topic, SUB, 0, 4) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_cursor_seek(srv, no, topic, SUB, 0, 1) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_cursor_seek(srv, no, topic, "", 0, 1) == RR_ERR_INVALID);
	CHECK(rr_server_lease_owner(srv, no, topic, SUB, &node, &session) == 0);
	CHECK(rr_server_lease_request(srv, no, topic, SUB, 9) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_lease_release(srv, no, topic, SUB, 9) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_lease_standbys(srv, no) == 0 && rr_server_lease_fenced(srv, no) == 0);

	CHECK(rr_server_snapshot_install(srv, no, ROOT "/none", 1, 1, members, RR_CONSENSUS_MEMBERS_MAX,
	                                 &count) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_snapshot_store(srv, no, 1, 0, bytes, sizeof(bytes), false) == RR_ERR_NOT_FOUND);
	rr_server_snapshot_clear(srv, no);
	CHECK(rr_server_snapshot_load(srv, no, 1, 1, members, RR_CONSENSUS_MEMBERS_MAX, &count) ==
	      RR_ERR_NOT_FOUND);
	memset(&snap, 0xff, sizeof(snap));
	CHECK(rr_snapshot_build(srv, no, &snap) == RR_ERR_NOT_FOUND && snap.files == NULL);
	rr_snapshot_free(&snap);
	CHECK(rr_snapshot_acquire(srv, no, &held) == RR_ERR_NOT_FOUND && held == NULL);
	rr_snapshot_release(srv, no);
	return 0;
}

/*
 * A local cursor is the only change since the last save, and that save fails: the next checkpoint
 * still saves the cursor, with no new entry.
 */
static int test_checkpoint_failed_save_keeps_cursor_dirty(void)
{
	static rr_config_t cfg;
	rr_server_topic_spec_t spec = {.name = "orders", .partition_count = 1};
	rr_server_t *srv = NULL;
	rr_meta_t m;
	uint32_t id = 0;
	uint64_t index = 0;

	/* A failed earlier run can leave the folder read-only, and then clean cannot empty it. */
	if (access(GROUP_DIR, F_OK) == 0) {
		CHECK(chmod(GROUP_DIR, 0755) == 0);
	}

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	cfg.global.checkpoint_interval_ms = 50;
	cfg.global.synced_mark_interval_ms = RR_CONFIG_DURATION_OFF;

	/* No flush in the case: the cursor stays local and makes no entry. */
	cfg.global.ack_flush_interval_ms = 60000;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK && default_ready(srv) == 0);
	CHECK(rr_server_topic_create(srv, &spec, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);

	for (uint8_t k = 1; k <= 5; k++) {
		CHECK(commit_to_topic(srv, id, k, k) == 0);
	}

	CHECK(tick_checkpoint(srv, 300) == 0);

	uint64_t applied = rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID);

	/* Run as root, the folder stays writable and the case proves nothing: it fails instead. */
	CHECK(chmod(GROUP_DIR, 0555) == 0);
	CHECK(access(GROUP_DIR, W_OK) != 0);
	CHECK(rr_server_cursor_ack(srv, RR_GROUP_DEFAULT_ID, id, SUB, 0, 3) == RR_OK);
	CHECK(tick_for(srv, 300) == 0);
	CHECK(chmod(GROUP_DIR, 0755) == 0);
	CHECK(rr_meta_load(GROUP_DIR, RR_GROUP_DEFAULT_ID, &m) == RR_OK);

	bool before = m.local_cursor_count == 0;

	rr_meta_free(&m);
	CHECK(before);
	CHECK(tick_for(srv, 300) == 0);
	CHECK(rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID) == applied);
	CHECK(rr_meta_load(GROUP_DIR, RR_GROUP_DEFAULT_ID, &m) == RR_OK);

	bool saved = m.applied_index == applied && m.local_cursor_count == 1 &&
	             m.local_cursors[0].topic_id == id && m.local_cursors[0].value == 3;

	rr_meta_free(&m);
	CHECK(saved);
	rr_server_destroy(srv);
	return 0;
}

/*
 * A group that is not open here is "not found", or 0 where no status is returned, while the default
 * group holds a snapshot, a cursor and a lease that the same calls would find. The cluster group is
 * read by id 0 and is no data group.
 */
static int test_unknown_group(void)
{
	static rr_config_t cfg;
	static rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	const uint32_t def = RR_GROUP_DEFAULT_ID;
	const uint32_t no = 7;
	rr_server_t *srv = NULL;
	const rr_snapshot_t *held = NULL;
	rr_mem_stats_t before;
	rr_mem_stats_t after;
	uint64_t value = 0;
	uint64_t session = 0;
	uint32_t generation = 0;
	uint32_t node = 0;
	uint32_t id = 0;

	CHECK(snap_server(&cfg, false, &srv, &id, 0) == 0);
	CHECK(rr_server_cursor_ack(srv, def, id, SUB, 0, 3) == RR_OK);
	CHECK(rr_server_lease_request(srv, def, id, SUB, 9) == RR_OK);

	for (int i = 0; i < 100 && !rr_server_lease_owner(srv, def, id, SUB, &node, &session); i++) {
		CHECK(tick_for(srv, 50) == 0);
	}

	rr_server_cursor_get(srv, def, id, SUB, 0, &generation, &value);
	CHECK(value == 3 && rr_server_lease_owner(srv, def, id, SUB, &node, &session) == 1 &&
	      rr_server_lease_standbys(srv, def) == 1);
	CHECK(rr_server_is_leader(srv, def) && rr_server_term(srv, def) == 1 &&
	      rr_server_applied_index(srv, def) > 0 && rr_server_checkpoint_index(srv, def) > 0 &&
	      rr_server_log_floor(srv, def) > 0 && rr_server_snapshot_index(srv, def) > 0);
	CHECK(rr_server_group_members(srv, def, members, RR_CONSENSUS_MEMBERS_MAX) == 1);

	CHECK(!rr_server_is_leader(srv, no) && rr_server_term(srv, no) == 0 &&
	      rr_server_applied_index(srv, no) == 0);
	CHECK(rr_server_checkpoint_index(srv, no) == 0 && rr_server_log_floor(srv, no) == 0 &&
	      rr_server_snapshot_index(srv, no) == 0);
	CHECK(rr_server_group_members(srv, no, members, RR_CONSENSUS_MEMBERS_MAX) == 0);
	CHECK(not_a_data_group(srv, no, id) == 0);

	/* The cluster group: read by id 0, refused where a data group is meant. */
	uint64_t cluster_applied = rr_server_applied_index(srv, RR_GROUP_CLUSTER_ID);

	CHECK(rr_server_is_leader(srv, RR_GROUP_CLUSTER_ID) &&
	      rr_server_term(srv, RR_GROUP_CLUSTER_ID) == 1 && cluster_applied > 0 &&
	      cluster_applied != rr_server_applied_index(srv, def));
	CHECK(rr_server_group_members(srv, RR_GROUP_CLUSTER_ID, members, RR_CONSENSUS_MEMBERS_MAX) ==
	      1);

	for (int i = 0; i < 100 && rr_server_snapshot_index(srv, RR_GROUP_CLUSTER_ID) == 0; i++) {
		CHECK(tick_for(srv, 50) == 0);
	}

	CHECK(rr_server_checkpoint_index(srv, RR_GROUP_CLUSTER_ID) > 0 &&
	      rr_server_log_floor(srv, RR_GROUP_CLUSTER_ID) > 0 &&
	      rr_server_snapshot_index(srv, RR_GROUP_CLUSTER_ID) > 0);
	CHECK(not_a_data_group(srv, 0, id) == 0);
	CHECK(tick_for(srv, 50) == 0 &&
	      rr_server_applied_index(srv, RR_GROUP_CLUSTER_ID) == cluster_applied);

	/* A release for another group leaves the held manifest of the default group. */
	CHECK(rr_snapshot_acquire(srv, def, &held) == RR_OK);
	rr_mem_get_total_stats(&before);
	rr_snapshot_release(srv, no);
	rr_mem_get_total_stats(&after);
	CHECK(after.used_bytes == before.used_bytes);
	rr_snapshot_release(srv, def);
	rr_mem_get_total_stats(&after);
	CHECK(after.used_bytes < before.used_bytes);
	rr_server_destroy(srv);
	return 0;
}

#ifdef RR_TEST_HOOKS
#define G2_LOG TXLOG "/2/log-00000000000000000001.bin"
#define G2_SEG TOPICS "/2/bills" SEG_FILE
#define G0_LOG TXLOG "/0/log-00000000000000000001.bin"

static uint8_t kept_bytes[4u << 20];
static uint8_t now_bytes[1u << 16];
static uint8_t g2_old_meta[1u << 16];

static int last_nonzero(const char *path, uint64_t *off)
{
	rr_file_t f;
	uint64_t size = 0;
	uint8_t b = 0;
	size_t n = 0;

	*off = 0;
	CHECK(rr_file_open(path, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_size(&f, &size) == RR_OK);

	for (uint64_t i = size; i > 0 && *off == 0; i--) {
		CHECK(rr_file_pread(&f, &b, 1, i - 1, &n) == RR_OK && n == 1);
		*off = b != 0 ? i - 1 : 0;
	}

	rr_file_close(&f);
	CHECK(*off > RR_FILE_HEADER_BYTES);
	return 0;
}

static int read_whole(const char *path, uint8_t *buf, size_t cap, size_t *len)
{
	rr_file_t f;
	uint64_t size = 0;

	CHECK(rr_file_open(path, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_size(&f, &size) == RR_OK && size <= cap);
	CHECK(rr_file_pread(&f, buf, (size_t) size, 0, len) == RR_OK && *len == size);
	rr_file_close(&f);
	return 0;
}

static int keep_file(const char *path, size_t *len)
{
	return read_whole(path, kept_bytes, sizeof(kept_bytes), len);
}

static int file_unchanged(const char *path, size_t len)
{
	rr_file_t f;
	uint64_t size = 0;
	size_t n = 0;

	CHECK(rr_file_open(path, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_size(&f, &size) == RR_OK && size == len);

	for (size_t at = 0; at < len; at += n) {
		size_t want = len - at < sizeof(now_bytes) ? len - at : sizeof(now_bytes);

		CHECK(rr_file_pread(&f, now_bytes, want, at, &n) == RR_OK && n == want);
		CHECK(memcmp(now_bytes, kept_bytes + at, n) == 0);
	}

	rr_file_close(&f);
	return 0;
}

static int commit_bills(rr_server_t *srv, uint32_t topic_id, uint64_t seq)
{
	static const uint8_t value[1] = {7};
	rr_txn_msg_t m = {0};
	rr_txn_payload_t p = {0};
	uint64_t index = 0;
	uint64_t start = 0;
	uint64_t now = 0;

	m.topic_id = topic_id;
	memset(m.rec.idem_key, (int) seq, RR_IDEM_KEY_BYTES);
	m.rec.value = value;
	m.rec.value_len = 1;
	p.producer_id = 1;
	p.txn_seq = seq;
	p.msgs = &m;
	p.msg_count = 1;
	CHECK(rr_server_commit(srv, 2, &p, &index) == RR_OK);
	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (rr_server_applied_index(srv, 2) < index) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < 5000000u);
	}

	return 0;
}

/*
 * Groups 2 (topic bills, three messages) and 3. g2_old_meta gets group 2's state before them.
 * mark_ms is [storage] synced_mark_interval.
 */
static int synced_setup(rr_config_t *cfg, bool encrypted, size_t *old_meta_len, uint64_t mark_ms)
{
	rr_server_t *srv = NULL;
	rr_server_topic_spec_t bills = {.name = "bills", .group = "billing", .create_group = true};
	rr_server_topic_spec_t audit = {.name = "audit", .group = "audit", .create_group = true};
	uint32_t bills_id = 0;
	uint32_t id = 0;
	uint64_t index = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(cfg, encrypted);
	cfg->global.cluster_txlog_file_bytes = 4ull << 20;
	cfg->global.synced_mark_interval_ms = mark_ms;

	if (encrypted) {
		CHECK(rr_crypto_create_kek(KEK) == RR_OK);
	}

	CHECK(rr_server_create(cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(rr_server_topic_create(srv, &bills, &bills_id, &index) == RR_OK);
	CHECK(run_topic(srv, index, bills_id) == 0);
	CHECK(rr_server_topic_create(srv, &audit, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);
	CHECK(standalone_runs(srv, 2) == 0 && standalone_runs(srv, 3) == 0);

	if (old_meta_len != NULL) {
		rr_server_destroy(srv);
		CHECK(read_whole(TXLOG "/2/meta.mta", g2_old_meta, sizeof(g2_old_meta), old_meta_len) == 0);
		CHECK(rr_server_create(cfg, &srv) == RR_OK);
		CHECK(tick_for(srv, 100) == 0 && standalone_runs(srv, 2) == 0);
	}

	for (uint64_t seq = 1; seq <= 3; seq++) {
		CHECK(commit_bills(srv, bills_id, seq) == 0);
	}

	rr_server_destroy(srv);
	return 0;
}
#endif

/*
 * Damage in the last block of a log or segment, below the last checkpoint, holds the group out and
 * keeps every byte for a repair. Past the checkpoint the synced mark does the same for the log;
 * with the mark off it is still taken for a torn write.
 */
static int test_synced_damage(bool encrypted)
{
#ifdef RR_TEST_HOOKS
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	rr_path_kind_t kind = RR_PATH_OTHER;
	uint64_t off = 0;
	size_t len = 0;

	CHECK(synced_setup(&cfg, encrypted, NULL, 1000) == 0);
	CHECK(last_nonzero(G2_LOG, &off) == 0 && flip_byte(G2_LOG, off) == 0);
	CHECK(keep_file(G2_LOG, &len) == 0);
	CHECK(group_2_held(&cfg) == 0 && file_unchanged(G2_LOG, len) == 0);

	CHECK(synced_setup(&cfg, encrypted, NULL, 1000) == 0);
	CHECK(last_nonzero(G2_SEG, &off) == 0 && flip_byte(G2_SEG, off) == 0);
	CHECK(keep_file(G2_SEG, &len) == 0);
	CHECK(group_2_held(&cfg) == 0 && file_unchanged(G2_SEG, len) == 0);

	/* The cluster group's log. */
	CHECK(synced_setup(&cfg, encrypted, NULL, 1000) == 0);
	CHECK(last_nonzero(G0_LOG, &off) == 0 && flip_byte(G0_LOG, off) == 0);
	CHECK(keep_file(G0_LOG, &len) == 0);
	CHECK(rr_server_create(&cfg, &srv) == RR_ERR_CORRUPT && srv == NULL);
	CHECK(file_unchanged(G0_LOG, len) == 0);

	/* A crash before the checkpoint that covers the last entry: the synced mark covers it. */
	size_t meta_len = 0;

	CHECK(synced_setup(&cfg, encrypted, &meta_len, 1000) == 0);
	CHECK(put_file(TXLOG "/2/meta.mta", g2_old_meta, meta_len) == 0);
	CHECK(last_nonzero(G2_LOG, &off) == 0 && flip_byte(G2_LOG, off) == 0);
	CHECK(keep_file(G2_LOG, &len) == 0);
	CHECK(group_2_held(&cfg) == 0 && file_unchanged(G2_LOG, len) == 0);

	/* With the mark off, that damage still reads as a torn write. */
	CHECK(synced_setup(&cfg, encrypted, &meta_len, RR_CONFIG_DURATION_OFF) == 0);
	CHECK(rr_path_kind(TXLOG "/2/synced.mta", &kind) == RR_ERR_NOT_FOUND);
	CHECK(put_file(TXLOG "/2/meta.mta", g2_old_meta, meta_len) == 0);
	CHECK(last_nonzero(G2_LOG, &off) == 0 && flip_byte(G2_LOG, off) == 0);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(tick_for(srv, 100) == 0);
	CHECK(standalone_runs(srv, 2) == 0 && standalone_runs(srv, 3) == 0);
	rr_server_destroy(srv);
#else
	RR_UNUSED(encrypted);
#endif
	return 0;
}

#ifdef RR_TEST_HOOKS
/* Tick until the node's own health has the log-full reason (want) or has none. */
static int wait_log_full(rr_server_t *srv, bool want)
{
	uint8_t state = 0;
	uint32_t reasons = 0;

	for (int t = 0; t < 5000; t++) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_server_node_health(srv, rr_server_node_id(srv), &state, &reasons) != 0);

		if (((reasons & RR_NET_HEALTH_LOG_FULL) != 0) == want) {
			CHECK(state == (want ? RR_NET_HEALTH_STATE_DEGRADED : RR_NET_HEALTH_STATE_OK));
			return 0;
		}

		rr_clock_sleep_ms(1);
	}

	return 1;
}

/* Propose one entry to group: the first goes in, then each is refused while the log is full. */
static int fill_log(rr_server_t *srv, uint32_t group, uint64_t *held)
{
	rr_setting_change_t c = {.key = RR_NET_SETTING_MAX_INFLIGHT_APPENDS, .value = 77};
	uint8_t setting[RR_SETTING_PAYLOAD_BYTES];
	uint8_t commit[64];
	rr_txn_payload_t p = {.producer_id = 1, .txn_seq = 1};
	bool cluster = group == RR_GROUP_CLUSTER_ID;
	const uint8_t *payload = cluster ? setting : commit;
	uint8_t kind = cluster ? RR_TXLOG_SETTING : RR_TXLOG_COMMIT;
	size_t len = sizeof(setting);
	uint64_t index = 0;

	CHECK(rr_setting_encode(&c, setting) == RR_OK);
	CHECK(cluster || rr_txn_payload_encode(&p, commit, sizeof(commit), &len) == RR_OK);
	CHECK(rr_server_test_log_full(srv, group, RR_ERR_NOSPACE) == RR_OK);
	CHECK(rr_server_test_propose(srv, group, kind, payload, len, held) == RR_OK);
	CHECK(wait_log_full(srv, true) == 0);
	CHECK(rr_server_test_propose(srv, group, kind, payload, len, &index) == RR_ERR_TIMEOUT);
	CHECK(tick_for(srv, 1500) == 0 && wait_log_full(srv, true) == 0);
	CHECK(rr_server_is_leader(srv, group) && rr_server_applied_index(srv, group) < *held);
	CHECK(rr_server_test_log_full(srv, group, RR_OK) == RR_OK);
	return 0;
}

/*
 * The disk has space again, but the entries that the log writer gave back are written only from the
 * next tick. No tick runs here: one commit may join the entries that wait, and no other gets in.
 */
static int timed_waits_for_held(rr_server_t *srv)
{
	rr_txn_payload_t p = {.producer_id = 1, .txn_seq = 1};
	uint64_t index = 0;
	int queued = 0;
	int late = 0;

	/* The writer keeps the first entry itself: it gives entries back only when there are two. */
	for (int t = 0; queued < 2; t++) {
		CHECK(t < 100);
		CHECK(rr_server_test_log_full(srv, RR_GROUP_DEFAULT_ID, RR_OK) == RR_OK);
		CHECK(wait_log_full(srv, false) == 0 && (index == 0 || run_to(srv, index) == 0));
		CHECK(rr_server_test_log_full(srv, RR_GROUP_DEFAULT_ID, RR_ERR_NOSPACE) == RR_OK);

		for (queued = 0; queued < 50; queued++) {
			rr_status_t st = rr_server_commit(srv, RR_GROUP_DEFAULT_ID, &p, &index);

			if (st == RR_ERR_TIMEOUT) {
				break;
			}

			CHECK(st == RR_OK);
		}

		CHECK(queued > 0 && wait_log_full(srv, true) == 0);
	}

	CHECK(rr_server_test_log_full(srv, RR_GROUP_DEFAULT_ID, RR_OK) == RR_OK);

	for (int ms = 0; ms < 2000; ms += 10) {
		rr_status_t st = rr_server_commit(srv, RR_GROUP_DEFAULT_ID, &p, &index);

		CHECK(st == RR_OK || st == RR_ERR_TIMEOUT);
		late += st == RR_OK;
		rr_clock_sleep_ms(10);
	}

	CHECK(late <= 1);
	CHECK(wait_log_full(srv, false) == 0 && run_to(srv, index) == 0);
	CHECK(rr_server_commit(srv, RR_GROUP_DEFAULT_ID, &p, &index) == RR_OK);
	return run_to(srv, index);
}
#endif

/*
 * A single node whose log finds the disk full keeps its groups: it refuses writes at once, stays
 * the leader and resumes when space is back, without a restart. The cluster group the same.
 */
static int test_log_full_alone(void)
{
#ifdef RR_TEST_HOOKS
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	uint64_t held = 0;
	uint64_t index = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(default_ready(srv) == 0);
	CHECK(fill_log(srv, RR_GROUP_DEFAULT_ID, &held) == 0);
	CHECK(run_to(srv, held) == 0 && wait_log_full(srv, false) == 0);
	CHECK(commit_n(srv, 3, 1, &index) == 0 && run_to(srv, index) == 0);
	CHECK(timed_waits_for_held(srv) == 0);
	CHECK(fill_log(srv, RR_GROUP_CLUSTER_ID, &held) == 0);
	CHECK(run_cluster(srv, held) == 0 && wait_log_full(srv, false) == 0);
	CHECK(set_setting(srv, RR_NET_SETTING_MAX_FRAME_BYTES, 2u << 20) == 0);
	rr_server_destroy(srv);
#endif
	return 0;
}

#ifdef RR_TEST_HOOKS
static int g_seg_stalled;
static int g_seg_cleared;
static int g_writer_failed;

static void seg_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];

	RR_UNUSED(ctx);
	memcpy(buf, line, len);
	buf[len] = '\0';
	g_seg_stalled += level == RR_LOG_ERROR && strstr(buf, "applies no entry on this node") != NULL;
	g_seg_cleared += level == RR_LOG_INFO && strstr(buf, "take writes again") != NULL;
	g_writer_failed += level == RR_LOG_ERROR &&
	                   strstr(buf, "a writer of the topic segments of group") != NULL &&
	                   strstr(buf, "held out on this node") != NULL;
}

/* Tick until the node's own health has the segment-stalled reason (want) or has none. */
static int wait_seg_stalled(rr_server_t *srv, bool want)
{
	uint8_t state = 0;
	uint32_t reasons = 0;

	for (int t = 0; t < 5000; t++) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_server_node_health(srv, rr_server_node_id(srv), &state, &reasons) != 0);

		if (((reasons & RR_NET_HEALTH_SEGMENT_STALLED) != 0) == want) {
			CHECK(state == (want ? RR_NET_HEALTH_STATE_DEGRADED : RR_NET_HEALTH_STATE_OK));
			return 0;
		}

		rr_clock_sleep_ms(1);
	}

	return 1;
}

/* Commit one message with key and seq to the topic, without waiting for its apply. */
static int commit_only(rr_server_t *srv, uint32_t topic_id, uint8_t key, uint64_t *index)
{
	static const uint8_t value[1] = {7};
	rr_txn_msg_t m = {0};
	rr_txn_payload_t p = {0};

	m.topic_id = topic_id;
	memset(m.rec.idem_key, key, RR_IDEM_KEY_BYTES);
	m.rec.value = value;
	m.rec.value_len = 1;
	p.producer_id = 1;
	p.txn_seq = key;
	p.msgs = &m;
	p.msg_count = 1;
	CHECK(rr_server_commit(srv, RR_GROUP_DEFAULT_ID, &p, index) == RR_OK);
	return 0;
}

/* The files of the topic "full" hold the messages with keys 1 .. n, in order. */
static int full_holds(uint8_t n)
{
	rr_topic_reader_t *r = NULL;
	uint8_t key = 0;

	CHECK(rr_topic_reader_open(TOPICS "/1/full", 1, NULL, 1, &r) == RR_OK);

	for (;;) {
		rr_topic_msg_t m;
		bool got = false;

		CHECK(rr_topic_reader_next(r, UINT64_MAX, &m, &got) == RR_OK);

		if (!got) {
			break;
		}

		key++;
		CHECK(m.topic_seq == key && m.idem_key[0] == key);
	}

	rr_topic_reader_close(r);
	CHECK(key == n);
	return 0;
}

/* A node with the topic "full" in the default group and its first message applied. */
static int full_setup(rr_config_t *cfg, uint32_t writers, rr_server_t **srv, uint32_t *id)
{
	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(cfg, false);
	cfg->global.writer_threads = writers;
	CHECK(rr_server_create(cfg, srv) == RR_OK);
	CHECK(default_ready(*srv) == 0);
	CHECK(create_topic(*srv, "full", 1, id) == 0);
	CHECK(commit_to_topic(*srv, *id, 1, 1) == 0);
	g_seg_stalled = 0;
	g_seg_cleared = 0;
	g_writer_failed = 0;
	rr_log_set_level(RR_LOG_INFO);
	rr_log_set_sink(seg_sink, NULL);
	return 0;
}
#endif

/*
 * A writer whose segment finds the disk full (or no memory) keeps its run: the group applies no
 * entry, health is degraded, an ERROR repeats each second on the server clock, and the run is
 * tried again each second. Once it goes in, an INFO, the group applies again, every message is
 * in the files. The node never stops.
 */
static int test_segment_stall_alone(rr_status_t st)
{
#ifdef RR_TEST_HOOKS
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	uint32_t id = 0;
	uint64_t i2 = 0;
	uint64_t i3 = 0;

	CHECK(full_setup(&cfg, 2, &srv, &id) == 0);
	rr_server_test_clock_hold(true);
	rr_server_test_writer_fail(srv, 3, st);
	CHECK(commit_only(srv, id, 2, &i2) == 0);
	CHECK(wait_seg_stalled(srv, true) == 0 && g_seg_stalled == 1);
	CHECK(commit_only(srv, id, 3, &i3) == 0);
	CHECK(tick_for(srv, 50) == 0);
	CHECK(rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID) < i3 && g_seg_stalled == 1);

	for (int tries = 2; tries <= 3; tries++) {
		rr_server_test_clock_advance(1000000u);
		CHECK(tick_for(srv, 20) == 0 && wait_seg_stalled(srv, true) == 0);
		CHECK(g_seg_stalled == tries && g_seg_cleared == 0);
		CHECK(rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID) < i3);
	}

	rr_server_test_clock_advance(1000000u);
	CHECK(wait_seg_stalled(srv, false) == 0 && g_seg_cleared == 1);
	CHECK(run_to(srv, i3) == 0 && g_writer_failed == 0);
	rr_server_test_clock_hold(false);
	CHECK(commit_to_topic(srv, id, 4, 4) == 0);
	rr_log_set_sink(NULL, NULL);
	rr_log_set_level(RR_LOG_ERROR);
	rr_server_destroy(srv);
	CHECK(full_holds(4) == 0);
#else
	RR_UNUSED(st);
#endif
	return 0;
}

/*
 * A group closes while its writer is stalled with runs queued behind the stalled one: they are let
 * go, and the group opens again from its files and writes them from its log.
 */
static int test_segment_stall_close(void)
{
#ifdef RR_TEST_HOOKS
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	uint32_t id = 0;
	uint64_t index = 0;

	CHECK(full_setup(&cfg, 2, &srv, &id) == 0);
	rr_server_test_clock_hold(true);
	rr_server_test_writer_fail(srv, 1000000u, RR_ERR_NOSPACE);
	CHECK(commit_only(srv, id, 2, &index) == 0);
	CHECK(wait_seg_stalled(srv, true) == 0);
	CHECK(commit_only(srv, id, 3, &index) == 0);
	CHECK(tick_for(srv, 50) == 0);
	rr_server_test_writer_fail(srv, 0u, RR_OK);
	rr_server_test_close_group(srv, RR_GROUP_DEFAULT_ID);
	CHECK(tick_for(srv, 50) == 0 && default_ready(srv) == 0);
	CHECK(run_to(srv, index) == 0 && wait_seg_stalled(srv, false) == 0);
	CHECK(g_writer_failed == 0);
	rr_server_test_clock_hold(false);
	rr_log_set_sink(NULL, NULL);
	rr_log_set_level(RR_LOG_ERROR);
	rr_server_destroy(srv);
	CHECK(full_holds(3) == 0);
#endif
	return 0;
}

#ifdef RR_TEST_HOOKS
/* APPLY_WRITER_RUNS: the items one writer may have queued. */
#define WRITER_RUNS 4096u

static int g_left_full;

static void left_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];

	RR_UNUSED(ctx);
	memcpy(buf, line, len);
	buf[len] = '\0';
	g_left_full += level == RR_LOG_WARN && strstr(buf, "stopped with 4096 queued items") != NULL;
}

/* Commit n messages, each its own transaction, to the topic of group, and wait for their apply. */
static int commit_runs(rr_server_t *srv, uint32_t group, uint32_t topic_id, uint32_t n)
{
	static const uint8_t value[1] = {7};
	uint64_t index = 0;
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	for (uint32_t i = 1; i <= n;) {
		rr_txn_msg_t m = {.topic_id = topic_id, .rec = {.value = value, .value_len = 1}};
		rr_txn_payload_t p = {.producer_id = 1, .txn_seq = i, .msgs = &m, .msg_count = 1};

		memcpy(m.rec.idem_key, &i, sizeof(i));

		rr_status_t st = rr_server_commit(srv, group, &p, &index);

		CHECK(st == RR_OK || st == RR_ERR_NOMEM);
		i += st == RR_OK ? 1u : 0u;
		CHECK(st == RR_OK || rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < 60000000u);
	}

	while (rr_server_applied_index(srv, group) < index) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < 60000000u);
	}

	return 0;
}
#endif

/*
 * The last topic of a group is dropped while its writer is stalled with a full queue: the delete
 * waits on no write, lets the queue go and removes the files.
 */
static int test_group_delete_full_writer(void)
{
#ifdef RR_TEST_HOOKS
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	rr_server_topic_spec_t bills = {.name = "bills", .group = "billing", .create_group = true};
	uint32_t id = 0;
	uint64_t index = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	cfg.global.writer_threads = 1;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(default_ready(srv) == 0);
	CHECK(rr_server_topic_create(srv, &bills, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0 && tick_for(srv, 50) == 0);

	/* With the clock held no checkpoint takes a place in the queue and no stalled run is retried.
	 */
	rr_server_test_clock_hold(true);
	rr_server_test_writer_hold(srv, true);

	uint64_t written = rr_server_written_index(srv, 2);

	CHECK(commit_runs(srv, 2, id, WRITER_RUNS) == 0);
	CHECK(rr_server_written_index(srv, 2) == written);
	rr_server_test_writer_fail(srv, 8, RR_ERR_NOSPACE);
	rr_server_test_writer_hold(srv, false);
	CHECK(wait_seg_stalled(srv, true) == 0);
	CHECK(rr_server_written_index(srv, 2) == written);

	g_left_full = 0;
	rr_log_set_level(RR_LOG_WARN);
	rr_log_set_sink(left_sink, NULL);

	/* A delete that waits on the writer goes on after the 8 failures, with nothing left queued. */
	rr_server_test_clock_hold(false);
	CHECK(rr_server_topic_drop(srv, "bills", &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);
	rr_log_set_sink(NULL, NULL);
	rr_log_set_level(RR_LOG_ERROR);
	CHECK(g_left_full == 1);
	CHECK(group_gone(2));
	rr_server_test_writer_fail(srv, 0, RR_OK);
	CHECK(create_topic(srv, "after", 1, &id) == 0 && commit_to_topic(srv, id, 1, 1) == 0);
	rr_server_destroy(srv);
#endif
	return 0;
}

/*
 * Any other writer failure holds the group out: the node stays up and serves the cluster group,
 * and the next start writes the run from the log. With writers 0 every failure does.
 */
static int test_writer_failure_holds_out(uint32_t writers, rr_status_t st)
{
#ifdef RR_TEST_HOOKS
	static rr_server_test_group_t tg;
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	uint32_t id = 0;
	uint64_t index = 0;

	CHECK(full_setup(&cfg, writers, &srv, &id) == 0);
	rr_server_test_writer_fail(srv, 1, st);
	CHECK(commit_only(srv, id, 2, &index) == 0);

	for (int t = 0; t < 5000 && rr_server_test_group(srv, RR_GROUP_DEFAULT_ID, &tg) == RR_OK; t++) {
		CHECK(rr_server_tick(srv) == RR_OK);
		rr_clock_sleep_ms(1);
	}

	CHECK(rr_server_test_group(srv, RR_GROUP_DEFAULT_ID, &tg) == RR_ERR_NOT_FOUND);
	CHECK(writers == 0 || g_writer_failed == 1);
	CHECK(g_seg_stalled == 0);
	CHECK(tick_for(srv, 50) == 0);
	CHECK(set_setting(srv, RR_NET_SETTING_MAX_FRAME_BYTES, 2u << 20) == 0);
	rr_log_set_sink(NULL, NULL);
	rr_log_set_level(RR_LOG_ERROR);
	rr_server_destroy(srv);

	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK && default_ready(srv) == 0);
	CHECK(run_to(srv, index) == 0);
	CHECK(commit_to_topic(srv, id, 3, 3) == 0);
	rr_server_destroy(srv);
	CHECK(full_holds(3) == 0);
#else
	RR_UNUSED(writers);
	RR_UNUSED(st);
#endif
	return 0;
}

#ifdef RR_TEST_HOOKS
/* Tick until the node's own health has the index-stalled reason (want) or has none. */
static int wait_index_stalled(rr_server_t *srv, bool want)
{
	uint8_t state = 0;
	uint32_t reasons = 0;

	for (int t = 0; t < 5000; t++) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_server_node_health(srv, rr_server_node_id(srv), &state, &reasons) != 0);

		if (((reasons & RR_NET_HEALTH_INDEX_STALLED) != 0) == want) {
			CHECK(state == (want ? RR_NET_HEALTH_STATE_DEGRADED : RR_NET_HEALTH_STATE_OK));
			return 0;
		}

		rr_clock_sleep_ms(1);
	}

	return 1;
}
#endif

#ifdef RR_TEST_HOOKS
/* The files of partition 0 of the topic "stalled". */
static size_t stalled_files(void)
{
	uint64_t *bases = NULL;
	size_t n = 0;

	if (rr_segment_list(TOPICS "/1/stalled", 0, &bases, &n) != RR_OK) {
		n = 0;
	}

	rr_free(bases);
	return n;
}

/* The sealed files of partition 0 of "stalled" that have their id index. */
static size_t stalled_indexes(void)
{
	uint64_t *bases = NULL;
	size_t n = 0;
	size_t have = 0;

	if (rr_segment_list(TOPICS "/1/stalled", 0, &bases, &n) != RR_OK) {
		n = 0;
	}

	for (size_t i = 0; i + 1 < n; i++) {
		char path[256];
		rr_file_t f;

		f.fd = -1;

		if (rr_idindex_path(TOPICS "/1/stalled", 0, bases[i], path, sizeof(path)) == RR_OK &&
		    rr_file_open(path, RR_FILE_READ, &f) == RR_OK) {
			have++;
			rr_file_close(&f);
		}
	}

	rr_free(bases);
	return have;
}

static rlim_t open_fds(rlim_t below)
{
	rlim_t n = 0;

	for (rlim_t fd = 0; fd < below; fd++) {
		n += fcntl((int) fd, F_GETFD) != -1 ? 1u : 0u;
	}

	return n;
}
#endif

/*
 * A job of the index thread that waits 60 s makes the node DEGRADED until it is written. Its
 * partition rolls at the file size meanwhile, and the files that wait behind it hold no open file.
 */
static int test_index_stalled(void)
{
#ifdef RR_TEST_HOOKS
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	rr_server_topic_spec_t spec = {0};
	uint32_t id = 0;
	uint64_t index = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	cfg.global.segment_bytes_min = 1;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(default_ready(srv) == 0);
	spec.name = "stalled";
	spec.partition_count = 1;
	spec.segment_bytes = 64;
	CHECK(rr_server_topic_create(srv, &spec, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);

	rr_server_test_index_hold(srv, true);
	rr_server_test_clock_hold(true);

	for (uint8_t k = 1; k <= 4; k++) {
		CHECK(commit_to_topic(srv, id, k, k) == 0);
	}

	CHECK(stalled_files() == 4);

	/* 40 more waiting files with 16 free descriptors. */
	struct rlimit was;
	struct rlimit low;

	CHECK(getrlimit(RLIMIT_NOFILE, &was) == 0 && was.rlim_cur > 64u);
	low = was;
	low.rlim_cur = open_fds(was.rlim_cur > 4096u ? 4096u : was.rlim_cur) + 16u;
	CHECK(setrlimit(RLIMIT_NOFILE, &low) == 0);

	int failed = 0;

	for (uint8_t k = 5; k <= 44 && !failed; k++) {
		failed = commit_to_topic(srv, id, k, k);
	}

	CHECK(setrlimit(RLIMIT_NOFILE, &was) == 0);
	CHECK(!failed && stalled_files() == 44);
	CHECK(wait_index_stalled(srv, false) == 0);
	rr_server_test_clock_advance(59000000u);
	CHECK(wait_index_stalled(srv, false) == 0);
	rr_server_test_clock_advance(1000001u);
	CHECK(wait_index_stalled(srv, true) == 0);

	/* On the real clock, each job that starts as the one before it ends is not stalled. */
	rr_server_test_clock_hold(false);
	rr_server_test_index_hold(srv, false);
	CHECK(wait_index_stalled(srv, false) == 0);

	uint8_t state = 0;
	uint32_t reasons = 0;

	for (int t = 0; t < 5000 && stalled_indexes() < 43u; t++) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_server_node_health(srv, rr_server_node_id(srv), &state, &reasons) != 0);
		CHECK((reasons & RR_NET_HEALTH_INDEX_STALLED) == 0);
		rr_clock_sleep_ms(1);
	}

	CHECK(stalled_indexes() == 43u);
	rr_server_destroy(srv);
#endif
	return 0;
}

#define CLUSTER_DIR TXLOG "/0"
#define CLUSTER_META_TMP CLUSTER_DIR "/meta.mta.tmp"

typedef struct logrange {
	unsigned long long oldest; /* the first index of the oldest log file */
	unsigned long long newest; /* the first index of the newest log file */
} logrange_t;

static rr_status_t logrange_visit(const char *name, void *ctx)
{
	logrange_t *l = ctx;

	if (strncmp(name, "log-", 4) == 0) {
		unsigned long long v = strtoull(name + 4, NULL, 10);

		l->oldest = l->oldest == 0 || v < l->oldest ? v : l->oldest;
		l->newest = v > l->newest ? v : l->newest;
	}

	return RR_OK;
}

static int cluster_saved_index(uint64_t *index)
{
	rr_meta_t m;

	CHECK(rr_meta_load(CLUSTER_DIR, RR_GROUP_CLUSTER_ID, &m) == RR_OK);
	*index = m.applied_index;
	rr_meta_free(&m);
	return 0;
}

/*
 * The saves of the cluster checkpoint fail while the cluster log rolls. The log keeps every entry
 * after the checkpoint on disk, and the node starts again from the two.
 */
static int test_cluster_failed_save_keeps_log(void)
{
	static rr_config_t cfg;
	rr_server_topic_spec_t spec = {.name = "orders", .partition_count = 1};
	rr_server_alter_spec_t alter = {.name = "orders", .mask = RR_SERVER_ALTER_RETENTION};
	rr_server_t *srv = NULL;
	logrange_t files = {0, 0};
	uint32_t id = 0;
	uint64_t index = 0;
	uint64_t saved = 0;
	uint64_t after = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg, false);
	cfg.global.cluster_txlog_file_bytes = 4096;
	cfg.global.checkpoint_interval_ms = 50;
	cfg.global.txlog_retain_bytes = 0;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK && default_ready(srv) == 0);
	CHECK(rr_server_topic_create(srv, &spec, &id, &index) == RR_OK);
	CHECK(run_topic(srv, index, id) == 0);
	CHECK(tick_checkpoint(srv, 300) == 0);
	CHECK(cluster_saved_index(&saved) == 0);
	CHECK(saved == rr_server_applied_index(srv, RR_GROUP_CLUSTER_ID));

	/* A folder in the place of the temporary file: only the save of the state fails. */
	CHECK(rr_dir_create(CLUSTER_META_TMP) == RR_OK);

	for (uint32_t i = 0; i < 1000 && files.newest <= saved + 1; i++) {
		alter.expected_version = i + 1;
		alter.retention_ms = 1000000u + i;
		alter.confirm_reduction = true;
		CHECK(rr_server_topic_alter(srv, &alter, &index) == RR_OK && index != 0);
		CHECK(run_topic(srv, index, id) == 0);
		memset(&files, 0, sizeof(files));
		CHECK(rr_dir_list(CLUSTER_DIR, logrange_visit, &files) == RR_OK);
	}

	CHECK(files.newest > saved + 1);

	/* No entry follows: the next checkpoint rounds see the same applied index. */
	CHECK(tick_for(srv, 500) == 0);
	rr_server_destroy(srv);
	srv = NULL;
	CHECK(rr_dir_remove(CLUSTER_META_TMP) == RR_OK);
	CHECK(cluster_saved_index(&after) == 0 && after == saved);
	memset(&files, 0, sizeof(files));
	CHECK(rr_dir_list(CLUSTER_DIR, logrange_visit, &files) == RR_OK);

	rr_status_t st = rr_server_create(&cfg, &srv);

	if (files.oldest > saved + 1 || st != RR_OK) {
		fprintf(stderr, "saved applied index %llu, the log starts at %llu, start status %d\n",
		        (unsigned long long) saved, files.oldest, (int) st);
	}

	CHECK(files.oldest <= saved + 1);
	CHECK(st == RR_OK && run_cluster(srv, index) == 0);
	rr_server_destroy(srv);
	return 0;
}

int main(void)
{
	if (test_snapshot_recv(false) != 0 || test_snapshot_recv(true) != 0 ||
	    test_snapshot_swap(false) != 0 || test_snapshot_swap(true) != 0 ||
	    test_snapshot_stage_sealed() != 0 || test_snapshot_stream(false) != 0 ||
	    test_snapshot_stream(true) != 0 || test_snapshot_pin() != 0 ||
	    test_snapshot_after_drop() != 0 || test_snapshot_stage() != 0 ||
	    test_snapshot(false) != 0 || test_snapshot(true) != 0 || test_snapshot_prepared() != 0 ||
	    test_ext_precheck() != 0 || test_start_twice(false) != 0 || test_start_twice(true) != 0 ||
	    test_refuse_to_start() != 0 || test_role_checks() != 0 || test_commit_and_restart() != 0 ||
	    test_cluster_group() != 0 || test_topics(false) != 0 || test_topics(true) != 0 ||
	    test_topic_settings_frozen() != 0 || test_topic_file_lost() != 0 ||
	    test_topic_drop_crash() != 0 || test_compaction(0, 1) != 0 ||
	    test_compaction(1u << 20, 0) != 0 || test_reload() != 0 || test_reload_table() != 0 ||
	    test_reload_encryption_no_key() != 0 || test_reload_encryption_with_key() != 0 ||
	    test_reload_extensions() != 0 || test_reload_extensions_long_list() != 0 ||
	    test_reload_ext_settings() != 0 || test_reload_ext_setting_back() != 0 ||
	    test_reload_ext_setting_kept() != 0 || test_reload_ext_setting_no_room(false) != 0 ||
	    test_reload_ext_setting_no_room(true) != 0 || test_topic_ext() != 0 ||
	    test_ext_restore() != 0 || test_ext_missing() != 0 || test_standalone_new_group() != 0 ||
	    test_unknown_group() != 0 || test_standalone_lost_group() != 0 ||
	    test_group_open_fails() != 0 || test_group_open_lasting() != 0 ||
	    test_group_open_applied_read() != 0 || test_topic_folder_removed() != 0 ||
	    test_group_delete() != 0 || test_ext_file() != 0 || test_run_and_stop() != 0 ||
	    test_synced_damage(false) != 0 || test_synced_damage(true) != 0 ||
	    test_log_full_alone() != 0 || test_index_stalled() != 0 ||
	    test_segment_stall_alone(RR_ERR_NOSPACE) != 0 ||
	    test_segment_stall_alone(RR_ERR_NOMEM) != 0 || test_segment_stall_close() != 0 ||
	    test_group_delete_full_writer() != 0 || test_writer_failure_holds_out(2, RR_ERR_IO) != 0 ||
	    test_writer_failure_holds_out(2, RR_ERR_LIMIT) != 0 ||
	    test_writer_failure_holds_out(0, RR_ERR_NOSPACE) != 0 ||
	    test_writer_failure_holds_out(0, RR_ERR_NOMEM) != 0 ||
	    test_checkpoint_failed_save_keeps_cursor_dirty() != 0 ||
	    test_cluster_failed_save_keeps_log() != 0) {
		clean();
		return 1;
	}

	clean();

	rr_mem_stats_t s;

	rr_mem_get_total_stats(&s);

	if (s.used_bytes != 0) {
		fprintf(stderr, "FAIL leak %llu bytes\n", (unsigned long long) s.used_bytes);
		return 1;
	}

	puts("server: ok");
	return 0;
}
