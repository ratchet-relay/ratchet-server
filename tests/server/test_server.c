#include <stdio.h>
#include <string.h>

#include "ratchet/abi/ext.h"
#include "ratchet/abi/hooks.h"
#include "ratchet/config/config_diff.h"
#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/dl.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/thread.h"
#include "ratchet/server/server.h"
#include "ratchet/storage/metafile.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "test_server.d"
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
	rm_dir(ROOT "/extensions/test_leader/topics/1");
	rm_dir(ROOT "/extensions/test_leader/topics");
	rm_dir(ROOT "/extensions/test_leader");
	rm_dir(ROOT "/extensions");
	rm_dir(TOPICS "/orders");
	rm_dir(TOPICS "/payments");
	rm_dir(TOPICS "/audit");
	rm_dir(TOPICS);
	rm_dir(GROUP_DIR);
	rm_dir(TXLOG);
	rm_dir(ROOT);
}

static void make_config(rr_config_t *cfg, bool encrypted)
{
	rr_config_defaults(cfg);
	cfg->global.bootstrap = true;
	snprintf(cfg->global.txlog_dir, sizeof(cfg->global.txlog_dir), "%s", TXLOG);
	snprintf(cfg->global.kek_path, sizeof(cfg->global.kek_path), "%s", KEK);
	snprintf(cfg->global.data_dir, sizeof(cfg->global.data_dir), "%s", TOPICS);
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
	CHECK(meta_exists());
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

	/* A new node with no bootstrap and no peers has no role and does not start. */
	make_config(&cfg, false);
	cfg.global.bootstrap = false;
	CHECK(rr_server_create(&cfg, &srv) == RR_ERR_INVALID && srv == NULL);

	/* A damaged metadata file stops the start. */
	make_config(&cfg, false);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	rr_server_destroy(srv);

	/* The saved member list wins: a restart does not need bootstrap. */
	cfg.global.bootstrap = false;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	rr_server_destroy(srv);
	cfg.global.bootstrap = true;

	rr_file_t f;

	CHECK(rr_file_open(META, RR_FILE_WRITE, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, "x", 1, 20) == RR_OK);
	rr_file_close(&f);
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_ERR_CORRUPT && srv == NULL);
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

/* Tick until the node has applied index. The test thread is the Raft thread. */
static int run_to(rr_server_t *srv, uint64_t index)
{
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (rr_server_applied_index(srv) < index) {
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
		CHECK(rr_server_commit(srv, &p, last_index) == RR_OK);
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

	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_is_leader(srv) && rr_server_term(srv) == 1 &&
	      rr_server_applied_index(srv) == 1);
	CHECK(copy_file(META, ROOT "/meta.old") == 1);
	CHECK(commit_n(srv, 1, 20, &index) == 0 && index == 21);
	CHECK(run_to(srv, 21) == 0);
	rr_server_destroy(srv);

	/* A clean stop saved a checkpoint. A new term appends one no-op. */
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_term(srv) == 2 && rr_server_applied_index(srv) == 22);
	CHECK(commit_n(srv, 21, 5, &index) == 0 && index == 27);
	CHECK(run_to(srv, 27) == 0);
	rr_server_destroy(srv);

	/* A crash before any checkpoint: the old file, the whole log replays through consensus. */
	CHECK(copy_file(ROOT "/meta.old", META) == 1);
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_term(srv) == 3 && rr_server_applied_index(srv) == 28);
	rr_server_destroy(srv);
	return 0;
}

static int create_topic(rr_server_t *srv, const char *name, uint32_t parts, uint32_t *id)
{
	rr_server_topic_spec_t spec = {0};
	uint64_t index = 0;

	spec.name = name;
	spec.partition_count = parts;
	CHECK(rr_server_topic_create(srv, &spec, id, &index) == RR_OK);
	CHECK(run_to(srv, index) == 0);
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
	CHECK(rr_server_commit(srv, &p, &index) == RR_OK);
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
	CHECK(run_to(srv, index) == 0);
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
		CHECK(id == 2 && run_to(srv, index) == 0);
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

	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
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
	rm_dir(TOPICS "/audit-2");

	/* A crash before any checkpoint: the log creates the topics again over the files. */
	CHECK(copy_file(ROOT "/meta.old", META) == 1);
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_topic_find(srv, "orders", &id) == RR_OK && id == 1);
	CHECK(rr_server_topic_find(srv, "payments", &id) == RR_OK);
	rr_server_destroy(srv);
	rm_dir(TOPICS "/audit-2");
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
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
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
	CHECK(file_exists(TOPICS "/orders/00001/00000000000000000000.prt"));
	CHECK(!file_exists(TOPICS "/orders/00002/00000000000000000000.prt"));

	/* The default shrinks to 1, and a replay from the old checkpoint still uses the log. */
	cfg.topic_defaults.partitions = 1;
	CHECK(copy_file(ROOT "/meta.old", META) == 1);
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_topic_find(srv, "payments", &id) == RR_OK && id == 2);
	rr_server_destroy(srv);
	CHECK(check_partitions(1, 2) == 0 && check_partitions(2, 8) == 0);
	CHECK(!file_exists(TOPICS "/payments/00008/00000000000000000000.prt"));
	return 0;
}

static int put_back_files(void)
{
	CHECK(rr_dir_create_all(TOPICS "/orders/00000") == RR_OK);
	CHECK(copy_file(ROOT "/seg.pre", TOPICS "/orders" SEG_FILE) == 1);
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
	CHECK(copy_file(TOPICS "/orders" SEG_FILE, ROOT "/seg.pre") == 1);

	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_topic_drop(srv, "orders", &index) == RR_OK);
	CHECK(run_to(srv, index) == 0);
	CHECK(rr_server_topic_find(srv, "orders", &id) == RR_ERR_NOT_FOUND);
	CHECK(!file_exists(TOPICS "/orders" SEG_FILE));
	rr_server_destroy(srv);

	/* The old checkpoint and the files are back: the entry in the log removes the topic again. */
	CHECK(copy_file(ROOT "/meta.pre", META) == 1);
	CHECK(put_back_files() == 0);
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_topic_find(srv, "orders", &id) == RR_ERR_NOT_FOUND);
	CHECK(!file_exists(TOPICS "/orders" SEG_FILE));
	rr_server_destroy(srv);

	/* The checkpoint without the topic is saved and the files are still on disk: start removes
	 * them. */
	CHECK(put_back_files() == 0);
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_topic_find(srv, "orders", &id) == RR_ERR_NOT_FOUND);
	CHECK(!file_exists(TOPICS "/orders" SEG_FILE));

	/* A new topic of the same name starts clean, with a new id. */
	CHECK(create_topic(srv, "orders", 1, &id) == 0 && id == 2);
	rr_server_destroy(srv);
	rm_dir(TOPICS "/orders");
	return 0;
}

/* A topic file that the checkpoint says held messages is lost data: the node refuses to start. */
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

	CHECK(rr_file_unlink(TOPICS "/orders" SEG_FILE) == RR_OK);
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_ERR_CORRUPT && srv == NULL);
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
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);

	for (int round = 0; round < 6; round++) {
		CHECK(commit_n(srv, 1 + (uint64_t) round * 50, 50, &index) == 0);
		CHECK(run_to(srv, index) == 0);
	}

	CHECK(tick_for(srv, 400) == 0);
	CHECK(rr_server_checkpoint_index(srv) == index);

	logfiles_t after = log_files();

	if (expect_delete) {
		CHECK(after.first > 1 && after.first <= rr_server_checkpoint_index(srv));
		CHECK(rr_server_log_floor(srv) == after.first);
	} else {
		CHECK(after.count >= 5 && after.first == 1);
		CHECK(rr_server_log_floor(srv) == 1);
	}

	CHECK(rr_server_snapshot_index(srv) == rr_server_checkpoint_index(srv));

	rr_server_destroy(srv);

	/* The restart replays from the checkpoint, with the old files gone. */
	srv = NULL;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(rr_server_applied_index(srv) == index + 1);
	CHECK(rr_server_log_floor(srv) == after.first);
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
    "[cluster]\nbootstrap = true\n[server]\ntls_cert = c\ntls_key = k\ntls_ca = a\n[security]\n"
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

	/* Reload 1: the new extension loads, and its leader hook runs because this node leads. */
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
	CHECK(run_to(srv, index) == 0);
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
	CHECK(run_to(srv, index) == 0);
	version = 2;
	CHECK(ext_state(srv, "orders", &version, &count) == 0 && version == 2 && count == 0);
	CHECK(!file_exists(ROOT "/extensions/test_leader/topics/1/state.ext"));

	/* Enable again: version 3, the blob file is written. */
	es.disable_count = 0;
	es.enable[0] = "test_leader";
	es.enable_count = 1;
	es.expected_version = 2;
	CHECK(rr_server_topic_ext(srv, &es, &index) == RR_OK && index != 0);
	CHECK(run_to(srv, index) == 0);
	version = 3;
	CHECK(ext_state(srv, "orders", &version, &count) == 0 && version == 3 && count == 1);
	CHECK(file_exists(ROOT "/extensions/test_leader/topics/1/state.ext"));

	/* Disabling deletes the blob file. */
	es.enable_count = 0;
	es.disable[0] = "test_leader";
	es.disable_count = 1;
	es.expected_version = 3;
	CHECK(rr_server_topic_ext(srv, &es, &index) == RR_OK && index != 0);
	CHECK(run_to(srv, index) == 0);
	CHECK(!file_exists(ROOT "/extensions/test_leader/topics/1/state.ext"));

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
	CHECK(run_to(srv, index) == 0);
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
	CHECK(run_to(srv, index) == 0);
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
	CHECK(rr_server_applied_index(srv) < index);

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
		CHECK(run_to(srv, third) == 0);
	}

	CHECK(run_to(srv, index) == 0);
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
	CHECK(run_to(srv, index) == 0);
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
	CHECK(run_to(srv, index) == 0);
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
	CHECK(rr_server_ext_file_propose(srv, &sp, &index) == RR_OK && run_to(srv, index) == 0);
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

	CHECK(rr_server_ext_precheck(three, 3, NULL, 0, false, fake_state, NULL, NULL) == RR_OK);
	CHECK(rr_server_ext_precheck(NULL, 0, ab, 2, false, fake_state, NULL, NULL) == RR_OK);
	CHECK(rr_server_ext_precheck(three, 3, ab, 2, false, NULL, NULL, NULL) == RR_ERR_INVALID);
	return 0;
}

int main(void)
{
	if (test_ext_precheck() != 0 || test_start_twice(false) != 0 || test_start_twice(true) != 0 ||
	    test_refuse_to_start() != 0 || test_commit_and_restart() != 0 || test_topics(false) != 0 ||
	    test_topics(true) != 0 || test_topic_settings_frozen() != 0 ||
	    test_topic_file_lost() != 0 || test_topic_drop_crash() != 0 || test_compaction(0, 1) != 0 ||
	    test_compaction(1u << 20, 0) != 0 || test_reload() != 0 || test_reload_table() != 0 ||
	    test_reload_extensions() != 0 || test_reload_ext_settings() != 0 || test_topic_ext() != 0 ||
	    test_ext_restore() != 0 || test_ext_missing() != 0 || test_ext_file() != 0 ||
	    test_run_and_stop() != 0) {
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
