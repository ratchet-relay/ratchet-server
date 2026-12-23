/* SPDX-License-Identifier: AGPL-3.0-only */

#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/server/server.h"
#include "ratchet/storage/metafile.h"
#include "ratchet/storage/segment.h"
#include "ratchet/storage/segment_files.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "test_server_crash_drop.d"
#define TXLOG ROOT "/txlog"
#define GROUP_DIR TXLOG "/1"
#define TOPICS ROOT "/topics"
#define TOPIC_NAME "victim"
#define TOPIC_DIR TOPICS "/1/" TOPIC_NAME
#define KEEP_DIR TOPICS "/1/keep"
#define TOMB_DIR TOPICS "/1/.dropped-1"

#define ROUNDS 16u
#define MESSAGES 20u
#define PARTITIONS 2u
#define VALUE_BYTES 4096u
#define SEGMENT_BYTES (16u * 1024u)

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
	rm_dir(TOPIC_DIR);
	rm_dir(KEEP_DIR);
	rm_dir(TOMB_DIR);
	rm_dir(TOPICS "/1");
	rm_dir(TOPICS);
	rm_dir(GROUP_DIR);
	rm_dir(TXLOG);
	rm_dir(ROOT);
}

static void make_config(rr_config_t *cfg)
{
	rr_config_defaults(cfg);
	cfg->global.segment_bytes_min = 1;
	snprintf(cfg->global.txlog_dir, sizeof(cfg->global.txlog_dir), "%s", TXLOG);
	snprintf(cfg->global.data_dir, sizeof(cfg->global.data_dir), "%s", TOPICS);
	snprintf(cfg->global.datadir, sizeof(cfg->global.datadir), "%s", ROOT);
	cfg->global.encryption_enabled = false;
	cfg->topic_defaults.encryption_enabled = false;
	cfg->global.txlog_file_bytes = 1ull << 20;
	cfg->global.checkpoint_interval_ms = 20;
	cfg->global.txlog_retain_bytes = 0;
	rr_log_set_level(RR_LOG_ERROR);
}

static int run_to(rr_server_t *srv, uint64_t index)
{
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID) < index) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < 10000000u);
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
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < 10000000u);
	}

	return 0;
}

static rr_status_t commit_one(rr_server_t *srv, uint32_t topic_id, uint64_t txn_seq,
                              uint64_t *index)
{
	static uint8_t value[VALUE_BYTES];
	rr_txn_msg_t m = {0};
	rr_txn_payload_t p = {0};

	memset(value, (int) (txn_seq & 0xffu), sizeof(value));

	for (size_t i = 0; i < 8; i++) {
		m.rec.idem_key[i] = (uint8_t) (txn_seq >> (8u * i));
	}

	m.rec.idem_key[8] = 0xcd;
	m.topic_id = topic_id;
	m.rec.value = value;
	m.rec.value_len = sizeof(value);
	p.producer_id = 1;
	p.txn_seq = txn_seq;
	p.msgs = &m;
	p.msg_count = 1;
	return rr_server_commit(srv, RR_GROUP_DEFAULT_ID, &p, index);
}

/* The child: make the topic, fill it, say so, propose the drop, then tick until it is killed. */
static void child_main(int fd, uint32_t round)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	rr_server_topic_spec_t spec = {
	    .name = TOPIC_NAME, .partition_count = PARTITIONS, .segment_bytes = SEGMENT_BYTES};
	uint32_t topic_id = 0;
	uint64_t index = 0;
	uint64_t last = 0;

	make_config(&cfg);

	if (rr_server_create(&cfg, &srv) != RR_OK) {
		_exit(2);
	}

	if (rr_server_topic_find(srv, TOPIC_NAME, &topic_id) == RR_OK) {
		_exit(8);
	}

	if (rr_server_topic_create(srv, &spec, &topic_id, &index) != RR_OK ||
	    run_topic(srv, index, topic_id) != 0) {
		_exit(3);
	}

	for (uint32_t i = 0; i < MESSAGES; i++) {
		rr_status_t st = commit_one(srv, topic_id, ((uint64_t) round + 1u) * 1000u + i, &last);

		if (st == RR_ERR_NOMEM) {
			if (rr_server_tick(srv) != RR_OK) {
				_exit(4);
			}

			i--;
		} else if (st != RR_OK) {
			_exit(4);
		}
	}

	if (run_to(srv, last) != 0 || write(fd, &last, sizeof(last)) != (ssize_t) sizeof(last)) {
		_exit(5);
	}

	if (rr_server_topic_drop(srv, TOPIC_NAME, &index) != RR_OK) {
		_exit(6);
	}

	for (;;) {
		if (rr_server_tick(srv) != RR_OK) {
			_exit(7);
		}
	}
}

typedef struct count_ctx {
	uint64_t records;
	int files;
	int bad;
} count_ctx_t;

static char cur_part_dir[256];
static const char *count_dir = TOPIC_DIR;

static rr_status_t count_segment(const char *name, void *ctx);

static rr_status_t count_parts(const char *name, void *ctx)
{
	snprintf(cur_part_dir, sizeof(cur_part_dir), "%s/%s", count_dir, name);
	return rr_dir_list(cur_part_dir, count_segment, ctx);
}

static rr_status_t count_segment(const char *name, void *ctx)
{
	count_ctx_t *c = ctx;
	size_t len = strlen(name);
	char path[256];
	rr_segment_reader_t *r = NULL;
	rr_block_view_t v;
	bool got = true;

	if (len < 4 || strcmp(name + len - 4, ".prt") != 0) {
		return RR_OK;
	}

	if (snprintf(path, sizeof(path), "%s/%s", cur_part_dir, name) >= (int) sizeof(path)) {
		c->bad = 1;
		return RR_OK;
	}

	rr_status_t st = rr_segment_reader_open(path, NULL, &r);

	if (st != RR_OK) {
		fprintf(stderr, "cannot open %s, status %d\n", path, (int) st);
		c->bad = 1;
		return RR_OK;
	}

	while (got) {
		st = rr_segment_reader_next(r, &v, &got);

		if (st != RR_OK) {
			fprintf(stderr, "cannot read %s after %llu records in all, status %d\n", path,
			        (unsigned long long) c->records, (int) st);
			c->bad = 1;
			break;
		}

		if (got) {
			c->records += v.hdr.record_count;
		}
	}

	rr_segment_reader_close(r);
	c->files++;
	return RR_OK;
}

static rr_status_t noop_visit(const char *name, void *ctx)
{
	RR_UNUSED(name);
	RR_UNUSED(ctx);
	return RR_OK;
}

/* Tick until the store and the writers have every applied entry in the files. */
static int run_written(rr_server_t *srv)
{
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (rr_server_written_index(srv, RR_GROUP_DEFAULT_ID) <
	       rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID)) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < 10000000u);
	}

	return 0;
}

/* Tick until the folder of the dropped topic is gone: its files go after the entry is written. */
static int run_gone(rr_server_t *srv)
{
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (rr_dir_list(TOPIC_DIR, noop_visit, NULL) == RR_OK) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < 10000000u);
	}

	return 0;
}

/* Restart after the kill. The drop is whole or absent. A node that holds the topic drops it. */
static int verify(uint64_t acked_index, int *dropped)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	uint32_t topic_id = 0;
	rr_status_t found;

	make_config(&cfg);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK && srv != NULL);
	CHECK(rr_server_is_leader(srv, RR_GROUP_DEFAULT_ID));

	uint64_t first_applied = rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID);

	/* The create may stop its replay early, before the messages that the child acked. */
	CHECK(run_to(srv, acked_index) == 0);
	CHECK(run_written(srv) == 0);
	found = rr_server_topic_find(srv, TOPIC_NAME, &topic_id);

	if (found == RR_ERR_NOT_FOUND) {
		CHECK(run_gone(srv) == 0);
		*dropped = 1;
	} else {
		count_ctx_t c = {0};
		uint64_t index = 0;

		CHECK(found == RR_OK);
		CHECK(rr_dir_list(TOPIC_DIR, count_parts, &c) == RR_OK);

		if (c.bad != 0 || c.files < (int) PARTITIONS || c.records != MESSAGES) {
			fprintf(
			    stderr,
			    "bad %d, files %d, records %llu of %u, acked index %llu, applied %llu at create "
			    "and %llu now, written %llu\n",
			    c.bad, c.files, (unsigned long long) c.records, MESSAGES,
			    (unsigned long long) acked_index, (unsigned long long) first_applied,
			    (unsigned long long) rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID),
			    (unsigned long long) rr_server_written_index(srv, RR_GROUP_DEFAULT_ID));
		}

		CHECK(c.bad == 0 && c.files >= (int) PARTITIONS && c.records == MESSAGES);
		found = rr_server_topic_drop(srv, TOPIC_NAME, &index);

		/* The kill came after the cluster entry and before the data group followed it. */
		CHECK(found == RR_OK || found == RR_ERR_NOT_FOUND);
		CHECK(run_topic(srv, index, topic_id) == 0);
		CHECK(rr_server_topic_find(srv, TOPIC_NAME, &topic_id) == RR_ERR_NOT_FOUND);
		CHECK(run_gone(srv) == 0);
		*dropped = 0;
	}

	rr_server_destroy(srv);
	return 0;
}

static int test_kill_during_drop(void)
{
	int gone = 0;
	int kept = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);

	for (uint32_t round = 0; round < ROUNDS; round++) {
		int fds[2];
		uint64_t acked = 0;
		int dropped = 0;
		int status = 0;
		struct timespec jitter = {0, (long) (((uint64_t) round * 1973u) % 40000u) * 1000L};

		CHECK(pipe(fds) == 0);

		pid_t pid = fork();

		CHECK(pid >= 0);

		if (pid == 0) {
			close(fds[0]);
			child_main(fds[1], round);
			_exit(9);
		}

		close(fds[1]);
		CHECK(read(fds[0], &acked, sizeof(acked)) == (ssize_t) sizeof(acked) && acked > 0);
		nanosleep(&jitter, NULL);
		CHECK(kill(pid, SIGKILL) == 0);
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
		close(fds[0]);

		CHECK(verify(acked, &dropped) == 0);

		if (dropped) {
			gone++;
		} else {
			kept++;
		}
	}

	printf("drop survived the kill in %d rounds, was lost before the entry in %d\n", gone, kept);
	return 0;
}

#ifdef RR_TEST_HOOKS
static bool there(const char *path)
{
	rr_path_kind_t kind = RR_PATH_OTHER;

	return rr_path_kind(path, &kind) == RR_OK;
}

/* The records of every segment file under dir. */
static uint64_t records_in(const char *dir)
{
	count_ctx_t c = {0};

	count_dir = dir;

	rr_status_t st = rr_dir_list(dir, count_parts, &c);

	count_dir = TOPIC_DIR;
	return st == RR_OK && c.bad == 0 ? c.records : UINT64_MAX;
}

/* Commit count messages to the topic, keys from base, and run until they are applied. */
static int fill(rr_server_t *srv, uint32_t topic_id, uint64_t base, uint32_t count)
{
	uint64_t last = 0;

	for (uint32_t i = 0; i < count; i++) {
		rr_status_t st = commit_one(srv, topic_id, base + i, &last);

		if (st == RR_ERR_NOMEM) {
			CHECK(rr_server_tick(srv) == RR_OK);
			i--;
		} else {
			CHECK(st == RR_OK);
		}
	}

	return run_to(srv, last);
}

/* A node with the victim (id 1, two partitions) and keep (id 2), both filled; checkpoint saved. */
static int start_two(rr_config_t *cfg, rr_server_t **srv)
{
	rr_server_topic_spec_t spec = {
	    .name = TOPIC_NAME, .partition_count = PARTITIONS, .segment_bytes = SEGMENT_BYTES};
	rr_server_topic_spec_t keep = {.name = "keep", .partition_count = 1};
	uint32_t id = 0;
	uint64_t index = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(cfg);
	cfg->global.checkpoint_interval_ms = 3600000u;
	cfg->global.writer_threads = 2;
	CHECK(rr_server_create(cfg, srv) == RR_OK);
	CHECK(rr_server_topic_create(*srv, &spec, &id, &index) == RR_OK && id == 1);
	CHECK(run_topic(*srv, index, id) == 0);
	CHECK(rr_server_topic_create(*srv, &keep, &id, &index) == RR_OK && id == 2);
	CHECK(run_topic(*srv, index, id) == 0);
	CHECK(fill(*srv, 1, 1000, MESSAGES) == 0 && fill(*srv, 2, 2000, MESSAGES) == 0);
	rr_server_destroy(*srv);
	*srv = NULL;
	CHECK(rr_server_create(cfg, srv) == RR_OK);
	return 0;
}

/* Tick until neither the folder nor the tombstone of the victim is left: one checkpoint at most. */
static int ticks_to_gone(rr_server_t *srv)
{
	for (int t = 0; t < 20 && (there(TOPIC_DIR) || there(TOMB_DIR)); t++) {
		CHECK(rr_server_tick(srv) == RR_OK);
	}

	CHECK(!there(TOPIC_DIR) && !there(TOMB_DIR));
	return 0;
}

/*
 * The node stops at each step of a drop, as a crash would. The next start opens the group without
 * the topic, keeps every message of the other topic and leaves no tombstone after its first
 * checkpoint. Step 5 is a crash after step 2 whose rename did not reach the disk.
 */
static int test_drop_steps(void)
{
	static rr_config_t cfg;

	for (uint32_t step = 0; step <= 5; step++) {
		rr_server_t *srv = NULL;
		uint32_t id = 0;
		uint64_t index = 0;

		CHECK(start_two(&cfg, &srv) == 0);
		rr_server_test_drop_halt(srv, step == 5 ? 2u : step);
		CHECK(rr_server_topic_drop(srv, TOPIC_NAME, &index) == RR_OK);
		CHECK(run_topic(srv, index, 1) == 0);

		uint64_t dropped = rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID);

		if (step == 0) {
			CHECK(ticks_to_gone(srv) == 0);
			rr_server_destroy(srv);
			srv = NULL;
			CHECK(rr_server_create(&cfg, &srv) == RR_OK);
			CHECK(!there(TOPIC_DIR) && !there(TOMB_DIR));
			rr_server_destroy(srv);
			continue;
		}

		for (int t = 0; t < 20; t++) {
			CHECK(rr_server_tick(srv) == RR_OK);
		}

		bool saved = rr_server_checkpoint_index(srv, RR_GROUP_DEFAULT_ID) >= dropped;

		CHECK(saved == (step == 3 || step == 4));
		CHECK(there(TOPIC_DIR) == (step == 1));
		CHECK(there(TOMB_DIR) == (step != 1));
		rr_server_test_crash_close(srv);

		if (step == 5) {
			CHECK(rr_file_rename(TOMB_DIR, TOPIC_DIR) == RR_OK);
		}

		srv = NULL;
		CHECK(rr_server_create(&cfg, &srv) == RR_OK);
		CHECK(rr_server_is_leader(srv, RR_GROUP_DEFAULT_ID));
		CHECK(rr_server_topic_find(srv, TOPIC_NAME, &id) == RR_ERR_NOT_FOUND);
		CHECK(rr_server_topic_find(srv, "keep", &id) == RR_OK && id == 2);
		CHECK(records_in(KEEP_DIR) == MESSAGES);

		/* Below the drop the folder is back under its name, and the log drops it again. */
		CHECK(!there(TOMB_DIR) && there(TOPIC_DIR) == (step != 3 && step != 4));
		CHECK(ticks_to_gone(srv) == 0);
		rr_server_destroy(srv);
	}

	return 0;
}

/*
 * A checkpoint begun before the drop and saved after the folder went aside is below the drop: the
 * tombstone stays until the checkpoint past it.
 */
static int test_drop_after_pending_checkpoint(void)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	uint64_t index = 0;
	uint64_t last = 0;

	CHECK(start_two(&cfg, &srv) == 0);
	rr_server_destroy(srv);
	srv = NULL;
	cfg.global.checkpoint_interval_ms = 1;
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	rr_server_test_writer_hold(srv, true);
	CHECK(commit_one(srv, 1, 5000, &last) == RR_OK && run_to(srv, last) == 0);

	uint64_t before = rr_server_checkpoint_index(srv, RR_GROUP_DEFAULT_ID);

	for (int t = 0; t < 5; t++) {
		rr_clock_sleep_ms(2);
		CHECK(rr_server_tick(srv) == RR_OK);
	}

	CHECK(rr_server_checkpoint_index(srv, RR_GROUP_DEFAULT_ID) == before);
	CHECK(rr_server_topic_drop(srv, TOPIC_NAME, &index) == RR_OK);
	CHECK(run_topic(srv, index, 1) == 0);

	uint64_t dropped = rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID);

	CHECK(there(TOPIC_DIR));
	rr_server_test_writer_hold(srv, false);
	CHECK(rr_server_tick(srv) == RR_OK);

	uint64_t saved = rr_server_checkpoint_index(srv, RR_GROUP_DEFAULT_ID);

	CHECK(saved > before && saved < dropped);
	CHECK(there(TOMB_DIR) && !there(TOPIC_DIR));
	CHECK(ticks_to_gone(srv) == 0);
	CHECK(rr_server_checkpoint_index(srv, RR_GROUP_DEFAULT_ID) >= dropped);
	rr_server_destroy(srv);
	return 0;
}

/*
 * A topic made again under the name of a drop that held writers have not passed waits for that
 * drop: the new topic starts empty in a new folder once the writers pass it, before and after a
 * restart.
 */
static int test_recreate_held(void)
{
	static rr_config_t cfg;
	rr_server_topic_spec_t spec = {.name = TOPIC_NAME, .partition_count = 1};
	rr_server_t *srv = NULL;
	uint32_t id = 0;
	uint64_t index = 0;
	uint64_t create = 0;
	uint64_t last = 0;

	for (int crash = 0; crash <= 1; crash++) {
		CHECK(start_two(&cfg, &srv) == 0);
		rr_server_test_writer_hold(srv, true);
		CHECK(commit_one(srv, 1, 6000, &last) == RR_OK && run_to(srv, last) == 0);
		CHECK(rr_server_topic_drop(srv, TOPIC_NAME, &index) == RR_OK);
		CHECK(run_topic(srv, index, 1) == 0);
		CHECK(there(TOPIC_DIR) && !there(TOMB_DIR));

		CHECK(rr_server_topic_create(srv, &spec, &id, &create) == RR_OK && id == 3);

		for (int t = 0; t < 20; t++) {
			CHECK(rr_server_tick(srv) == RR_OK);
		}

		CHECK(!rr_server_topic_settled(srv, create, id));
		CHECK(there(TOPIC_DIR) && !there(TOMB_DIR));
		rr_server_test_writer_hold(srv, false);
		CHECK(run_topic(srv, create, id) == 0);
		CHECK(!there(TOMB_DIR) && records_in(TOPIC_DIR) == 0);
		CHECK(rr_segment_peek_topic_id(TOPIC_DIR "/00000/00000000000000000000.prt", &id) == RR_OK &&
		      id == 3);
		CHECK(commit_one(srv, 3, 7000, &last) == RR_OK && run_to(srv, last) == 0);
		CHECK(rr_server_tick(srv) == RR_OK);

		if (crash) {
			rr_server_test_crash_close(srv);
		} else {
			rr_server_destroy(srv);
		}

		srv = NULL;
		CHECK(rr_server_create(&cfg, &srv) == RR_OK);
		CHECK(rr_server_topic_find(srv, TOPIC_NAME, &id) == RR_OK && id == 3);
		CHECK(records_in(TOPIC_DIR) == 1 && records_in(KEEP_DIR) == MESSAGES);
		CHECK(!there(TOMB_DIR));
		rr_server_destroy(srv);
		srv = NULL;
	}

	return 0;
}

/* The log lines the cases below count. */
static const char *const needles[] = {
    "a new topic is not attached until the files of its dropped namesake",
    "so it is not attached yet",
    "the new topic is attached after",
    "because the folder of its dropped namesake cannot be moved aside",
    "is moved aside after a retry",
    "still waits for its checkpoint after",
    "group closed (group = 1)",
};
#define NEEDLES (sizeof(needles) / sizeof(needles[0]))
#define N_SKIP_START 0
#define N_SKIP_ERROR 1
#define N_SKIP_END 2
#define N_MOVE_ERROR 3
#define N_MOVE_RETRY 4
#define N_CLOSE_WAIT 5
#define N_CLOSED 6
static _Atomic int needle_seen[NEEDLES];

static void needle_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];

	if (level >= RR_LOG_WARN) {
		rr_log_stderr_sink(ctx, level, line, len);
	}

	memcpy(buf, line, len);
	buf[len] = '\0';

	for (size_t i = 0; i < NEEDLES; i++) {
		if (strstr(buf, needles[i]) != NULL) {
			atomic_fetch_add(&needle_seen[i], 1);
		}
	}
}

static void watch(bool on)
{
	for (size_t i = 0; on && i < NEEDLES; i++) {
		atomic_store(&needle_seen[i], 0);
	}

	rr_log_set_sink(on ? needle_sink : rr_log_stderr_sink, NULL);
	rr_log_set_level(on ? RR_LOG_INFO : RR_LOG_ERROR);
}

static int seen(size_t i)
{
	return atomic_load(&needle_seen[i]);
}

/* Tick n times, the held clock moving by us before each. */
static int tick_held(rr_server_t *srv, int n, uint64_t us)
{
	for (int t = 0; t < n; t++) {
		rr_server_test_clock_advance(us);
		CHECK(rr_server_tick(srv) == RR_OK);
	}

	return 0;
}

/* Tick until the topic change at index settles, 10 ms of held time and 1 ms of real time a step. */
static int held_settle(rr_server_t *srv, uint64_t index, uint32_t id)
{
	for (int t = 0; t < 3000 && !rr_server_topic_settled(srv, index, id); t++) {
		CHECK(tick_held(srv, 1, 10000) == 0);
		rr_clock_sleep_ms(1);
	}

	CHECK(rr_server_topic_settled(srv, index, id));
	return 0;
}

static uint64_t ckpt_of(rr_server_t *srv)
{
	return rr_server_checkpoint_index(srv, RR_GROUP_DEFAULT_ID);
}

/* Commit one message to the topic of group group_id and run until it is applied. */
static int commit_in(rr_server_t *srv, uint32_t group_id, uint32_t topic_id, uint64_t seq)
{
	static const uint8_t value[1] = {7};
	rr_txn_msg_t m = {0};
	rr_txn_payload_t p = {0};
	uint64_t last = 0;

	m.topic_id = topic_id;
	memset(m.rec.idem_key, (int) (seq & 0xffu), RR_IDEM_KEY_BYTES);
	m.rec.idem_key[1] = (uint8_t) (seq >> 8);
	m.rec.value = value;
	m.rec.value_len = 1;
	p.producer_id = 2;
	p.txn_seq = seq;
	p.msgs = &m;
	p.msg_count = 1;
	CHECK(rr_server_commit(srv, group_id, &p, &last) == RR_OK);

	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (rr_server_applied_index(srv, group_id) < last) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < 10000000u);
	}

	return 0;
}

/*
 * The leader proposes no attach while the dropped namesake's files are there, one checkpoint a
 * second at most: a newer topic waits behind it, an alter of another topic and a publish to
 * another group go on. Once the delete may run, a group with nothing new to save deletes the
 * tombstone without a save, and both topics attach in order.
 */
static int test_recreate_waits_for_the_drop(void)
{
	static rr_config_t cfg;
	rr_server_topic_spec_t spec = {.name = TOPIC_NAME, .partition_count = 1};
	rr_server_topic_spec_t second = {.name = "second", .partition_count = 1};
	rr_server_topic_spec_t bills = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	rr_server_alter_spec_t al = {.name = "keep",
	                             .mask = RR_SERVER_ALTER_MAX_MESSAGE,
	                             .expected_version = 1,
	                             .max_message_bytes = 8192,
	                             .confirm_reduction = true};
	rr_server_t *srv = NULL;
	uint32_t bid = 0;
	uint32_t id = 0;
	uint32_t id2 = 0;
	uint64_t index = 0;
	uint64_t create = 0;
	uint64_t create2 = 0;
	uint64_t alter = 0;
	rr_server_test_group_t tg;

	CHECK(start_two(&cfg, &srv) == 0);
	CHECK(rr_server_topic_create(srv, &bills, &bid, &index) == RR_OK && bid == 3);
	CHECK(run_topic(srv, index, bid) == 0);
	watch(true);
	rr_server_test_clock_hold(true);
	rr_server_test_drop_halt(srv, 3);
	CHECK(rr_server_topic_drop(srv, TOPIC_NAME, &index) == RR_OK);
	CHECK(run_topic(srv, index, 1) == 0);

	uint64_t dropped = rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID);

	CHECK(tick_held(srv, 20, 1000) == 0);
	CHECK(ckpt_of(srv) >= dropped && there(TOMB_DIR));

	CHECK(rr_server_topic_create(srv, &spec, &id, &create) == RR_OK && id == 4);

	/* Refused until this node applied the first create. The flusher runs on real time. */
	rr_status_t cst = RR_ERR_TIMEOUT;

	for (int t = 0; t < 2000 && cst == RR_ERR_TIMEOUT; t++) {
		CHECK(tick_held(srv, 1, 1000) == 0);
		rr_clock_sleep_ms(1);
		cst = rr_server_topic_create(srv, &second, &id2, &create2);
	}

	CHECK(cst == RR_OK && id2 == 5);
	cst = RR_ERR_TIMEOUT;

	for (int t = 0; t < 2000 && cst == RR_ERR_TIMEOUT; t++) {
		CHECK(tick_held(srv, 1, 1000) == 0);
		rr_clock_sleep_ms(1);
		cst = rr_server_topic_alter(srv, &al, &alter);
	}

	CHECK(cst == RR_OK && alter > 0);

	/* 3.5 s of commits keep the group dirty: one save a second at most. */
	uint64_t ckpt = ckpt_of(srv);
	int saves = 0;

	for (int t = 0; t < 35; t++) {
		CHECK(commit_in(srv, RR_GROUP_DEFAULT_ID, 2, 9000u + (uint64_t) t) == 0);
		CHECK(tick_held(srv, 1, 100000) == 0);

		if (ckpt_of(srv) != ckpt) {
			ckpt = ckpt_of(srv);
			saves++;
		}
	}

	CHECK(saves >= 2 && saves <= 5);
	CHECK(rr_server_topic_settled(srv, alter, 2));
	CHECK(!rr_server_topic_settled(srv, create, id) && !rr_server_topic_settled(srv, create2, id2));
	CHECK(commit_in(srv, 2, bid, 1) == 0);
	CHECK(rr_server_test_group(srv, RR_GROUP_DEFAULT_ID, &tg) == RR_OK && tg.applied == tg.commit);
	CHECK(seen(N_SKIP_START) == 1 && seen(N_SKIP_ERROR) >= 2 && seen(N_SKIP_END) == 0);

	/* Saved past every entry, nothing new: only the release can delete the tombstone. */
	CHECK(tick_held(srv, 30, 100000) == 0);
	CHECK(ckpt_of(srv) == rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID) && there(TOMB_DIR));
	rr_server_test_drop_halt(srv, 0);

	CHECK(held_settle(srv, create, id) == 0 && held_settle(srv, create2, id2) == 0);
	CHECK(!there(TOMB_DIR) && records_in(TOPIC_DIR) == 0);
	CHECK(commit_in(srv, RR_GROUP_DEFAULT_ID, id, 1) == 0);
	CHECK(commit_in(srv, RR_GROUP_DEFAULT_ID, id2, 2) == 0);
	CHECK(seen(N_SKIP_END) == 1);
	rr_server_test_clock_hold(false);
	watch(false);
	rr_server_destroy(srv);
	return 0;
}

/*
 * The folder of a dropped topic cannot be moved aside: a topic made again under its name waits,
 * and the move is tried again each second; once it works the topic attaches.
 */
static int test_recreate_waits_for_a_failed_move(void)
{
	static rr_config_t cfg;
	rr_server_topic_spec_t spec = {.name = TOPIC_NAME, .partition_count = 1};
	rr_server_t *srv = NULL;
	uint32_t id = 0;
	uint64_t index = 0;
	uint64_t create = 0;

	/* A failed earlier run can leave the folder read-only, and then clean cannot empty it. */
	if (access(TOPICS "/1", F_OK) == 0) {
		CHECK(chmod(TOPICS "/1", 0755) == 0);
	}

	CHECK(start_two(&cfg, &srv) == 0);
	watch(true);
	rr_server_test_clock_hold(true);

	/* Run as root, the folder stays writable and the case proves nothing: it fails instead. */
	CHECK(chmod(TOPICS "/1", 0555) == 0);
	CHECK(access(TOPICS "/1", W_OK) != 0);
	CHECK(rr_server_topic_drop(srv, TOPIC_NAME, &index) == RR_OK);
	CHECK(run_topic(srv, index, 1) == 0);
	CHECK(tick_held(srv, 20, 1000) == 0);
	CHECK(there(TOPIC_DIR) && !there(TOMB_DIR));
	CHECK(rr_server_topic_create(srv, &spec, &id, &create) == RR_OK && id == 3);

	/* The flusher runs on real time: the create applies within the first steps. */
	for (int t = 0; t < 25; t++) {
		CHECK(tick_held(srv, 1, 100000) == 0);
		rr_clock_sleep_ms(2);
	}

	CHECK(!rr_server_topic_settled(srv, create, id));
	CHECK(seen(N_MOVE_ERROR) >= 1 && seen(N_MOVE_RETRY) == 0);
	CHECK(chmod(TOPICS "/1", 0755) == 0);

	CHECK(held_settle(srv, create, id) == 0 && seen(N_MOVE_RETRY) == 1);
	CHECK(!there(TOMB_DIR) && records_in(TOPIC_DIR) == 0 && records_in(KEEP_DIR) == MESSAGES);
	rr_server_test_clock_hold(false);
	watch(false);
	rr_server_destroy(srv);
	return 0;
}

/* The applied index in the saved meta of the default group. */
static uint64_t meta_applied(void)
{
	rr_meta_t m;

	if (rr_meta_load(GROUP_DIR, RR_GROUP_DEFAULT_ID, &m) != RR_OK) {
		return UINT64_MAX;
	}

	uint64_t applied = m.applied_index;

	rr_meta_free(&m);
	return applied;
}

/*
 * A group that failed with RR_ERR_CORRUPT is refused at once and closes after its checkpoint, which
 * waits for its held writers; another group answers meanwhile. A shutdown during the wait saves
 * and closes it.
 */
static int test_failed_close_waits_for_its_checkpoint(void)
{
	static rr_config_t cfg;
	rr_server_topic_spec_t bills = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};

	for (int shutdown = 0; shutdown <= 1; shutdown++) {
		rr_server_t *srv = NULL;
		uint32_t bid = 0;
		uint64_t index = 0;
		uint64_t last = 0;

		CHECK(start_two(&cfg, &srv) == 0);
		CHECK(rr_server_topic_create(srv, &bills, &bid, &index) == RR_OK && bid == 3);
		CHECK(run_topic(srv, index, bid) == 0);
		watch(true);
		rr_server_test_clock_hold(true);
		rr_server_test_writer_hold(srv, true);
		CHECK(commit_one(srv, 1, 6000, &last) == RR_OK && run_to(srv, last) == 0);

		uint64_t applied = rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID);

		CHECK(meta_applied() < applied);
		rr_server_test_fail_group_status(srv, RR_GROUP_DEFAULT_ID, RR_ERR_CORRUPT);
		CHECK(tick_held(srv, 5, 1000) == 0);
		CHECK(commit_one(srv, 1, 6001, &last) != RR_OK);
		CHECK(commit_in(srv, 2, bid, 1) == 0);
		CHECK(meta_applied() < applied && seen(N_CLOSED) == 0);

		if (shutdown) {
			rr_server_test_clock_hold(false);
			watch(false);
			rr_server_destroy(srv);
			CHECK(meta_applied() == applied);
			continue;
		}

		CHECK(tick_held(srv, 15, 100000) == 0);
		CHECK(seen(N_CLOSE_WAIT) >= 1 && seen(N_CLOSED) == 0 && meta_applied() < applied);
		rr_server_test_writer_hold(srv, false);
		CHECK(tick_held(srv, 20, 1000) == 0);
		CHECK(seen(N_CLOSED) == 1 && meta_applied() == applied);
		CHECK(commit_in(srv, 2, bid, 2) == 0);
		rr_server_test_clock_hold(false);
		watch(false);
		rr_server_destroy(srv);
	}

	return 0;
}

#endif

int main(void)
{
#ifdef RR_TEST_HOOKS
	CHECK(test_drop_steps() == 0);
	CHECK(test_drop_after_pending_checkpoint() == 0);
	CHECK(test_recreate_held() == 0);
	CHECK(test_recreate_waits_for_the_drop() == 0);
	CHECK(test_recreate_waits_for_a_failed_move() == 0);
	CHECK(test_failed_close_waits_for_its_checkpoint() == 0);
#endif
	CHECK(test_kill_during_drop() == 0);
	clean();
	printf("server_crash_drop ok\n");
	return 0;
}
