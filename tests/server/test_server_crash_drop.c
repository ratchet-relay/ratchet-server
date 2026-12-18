/* SPDX-License-Identifier: AGPL-3.0-only */

#include <signal.h>
#include <stdio.h>
#include <string.h>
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
#include "ratchet/storage/segment.h"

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
	uint8_t ready = 1;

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

	if (run_to(srv, last) != 0 || write(fd, &ready, 1) != 1) {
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

static rr_status_t count_segment(const char *name, void *ctx);

static rr_status_t count_parts(const char *name, void *ctx)
{
	snprintf(cur_part_dir, sizeof(cur_part_dir), "%s/%s", TOPIC_DIR, name);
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

	if (snprintf(path, sizeof(path), "%s/%s", cur_part_dir, name) >= (int) sizeof(path) ||
	    rr_segment_reader_open(path, NULL, &r) != RR_OK) {
		c->bad = 1;
		return RR_OK;
	}

	while (got) {
		if (rr_segment_reader_next(r, &v, &got) != RR_OK) {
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

/* Restart after the kill. The drop is whole or absent. A node that holds the topic drops it. */
static int verify(int *dropped)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	uint32_t topic_id = 0;
	rr_status_t found;

	make_config(&cfg);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK && srv != NULL);
	CHECK(rr_server_is_leader(srv, RR_GROUP_DEFAULT_ID));
	found = rr_server_topic_find(srv, TOPIC_NAME, &topic_id);

	if (found == RR_ERR_NOT_FOUND) {
		CHECK(rr_dir_list(TOPIC_DIR, noop_visit, NULL) != RR_OK);
		*dropped = 1;
	} else {
		count_ctx_t c = {0};
		uint64_t index = 0;

		CHECK(found == RR_OK);
		CHECK(rr_dir_list(TOPIC_DIR, count_parts, &c) == RR_OK);
		CHECK(c.bad == 0 && c.files >= (int) PARTITIONS && c.records == MESSAGES);
		found = rr_server_topic_drop(srv, TOPIC_NAME, &index);

		/* The kill came after the cluster entry and before the data group followed it. */
		CHECK(found == RR_OK || found == RR_ERR_NOT_FOUND);
		CHECK(run_topic(srv, index, topic_id) == 0);
		CHECK(rr_server_topic_find(srv, TOPIC_NAME, &topic_id) == RR_ERR_NOT_FOUND);
		CHECK(rr_dir_list(TOPIC_DIR, noop_visit, NULL) != RR_OK);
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
		uint8_t ready = 0;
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
		CHECK(read(fds[0], &ready, 1) == 1 && ready == 1);
		nanosleep(&jitter, NULL);
		CHECK(kill(pid, SIGKILL) == 0);
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
		close(fds[0]);

		CHECK(verify(&dropped) == 0);

		if (dropped) {
			gone++;
		} else {
			kept++;
		}
	}

	printf("drop survived the kill in %d rounds, was lost before the entry in %d\n", gone, kept);
	return 0;
}

int main(void)
{
	CHECK(test_kill_during_drop() == 0);
	clean();
	printf("server_crash_drop ok\n");
	return 0;
}
