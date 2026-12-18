/* SPDX-License-Identifier: AGPL-3.0-only */

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "ratchet/core/log.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/server/server.h"
#include "ratchet/storage/metafile.h"
#include "ratchet/storage/segment.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "test_server_crash.d"
#define TXLOG ROOT "/txlog"
#define GROUP_DIR TXLOG "/1"
#define TOPICS ROOT "/topics"
#define TOPIC_NAME "crash"
#define TOPIC_DIR TOPICS "/1/" TOPIC_NAME

#define ROUNDS 8u
#define WINDOW 32u
#define PARTITIONS 2u
#define VALUE_BYTES 4096u
#define SEGMENT_BYTES (64u * 1024u)

/* One message of the child's progress: the applied index and the commits applied so far. */
typedef struct ack {
	uint64_t applied;
	uint64_t commits;
} ack_t;

_Static_assert(sizeof(ack_t) == 16, "an ack must fit one atomic pipe write");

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

/* Small log files and a 1 s checkpoint, so a kill meets rolls, compaction and checkpoints. */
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
	cfg->global.checkpoint_interval_ms = 1000;
	cfg->global.txlog_retain_bytes = 0;
	rr_log_set_level(RR_LOG_ERROR);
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

	m.rec.idem_key[8] = 0xab;
	m.topic_id = topic_id;
	m.rec.value = value;
	m.rec.value_len = sizeof(value);
	p.producer_id = 1;
	p.txn_seq = txn_seq;
	p.msgs = &m;
	p.msg_count = 1;
	return rr_server_commit(srv, RR_GROUP_DEFAULT_ID, &p, index);
}

/* The child: recover, then commit with a window of open commits until the parent kills it. */
static void child_main(int fd, uint32_t round)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	uint32_t topic_id = 0;
	uint64_t window[WINDOW];
	size_t open = 0;
	uint64_t commits = 0;
	uint64_t next_seq = ((uint64_t) round + 1u) * 1000000u;

	make_config(&cfg);

	/* Odd rounds write on writer threads: each start replays what the round before left. */
	cfg.global.writer_threads = round % 2u == 1u ? 3u : 0u;

#ifdef RR_TEST_HOOKS
	/* Their writers are held in turns, so a kill meets a checkpoint that waits for them. */
	if (cfg.global.writer_threads > 0) {
		cfg.global.checkpoint_interval_ms = 20;
	}
#endif

	if (rr_server_create(&cfg, &srv) != RR_OK) {
		_exit(2);
	}

	if (rr_server_topic_find(srv, TOPIC_NAME, &topic_id) != RR_OK) {
		rr_server_topic_spec_t spec = {
		    .name = TOPIC_NAME, .partition_count = PARTITIONS, .segment_bytes = SEGMENT_BYTES};
		uint64_t index = 0;

		if (rr_server_topic_create(srv, &spec, &topic_id, &index) != RR_OK ||
		    run_topic(srv, index, topic_id) != 0) {
			_exit(3);
		}
	}

	for (;;) {
		while (open < WINDOW) {
			uint64_t index = 0;
			rr_status_t st = commit_one(srv, topic_id, next_seq, &index);

			if (st == RR_ERR_NOMEM) {
				break;
			}

			if (st != RR_OK) {
				_exit(4);
			}

			window[open++] = index;
			next_seq++;
		}

		if (rr_server_tick(srv) != RR_OK) {
			_exit(5);
		}

#ifdef RR_TEST_HOOKS
		uint64_t now_us = 0;

		if (cfg.global.writer_threads > 0 && rr_clock_monotonic_us(&now_us) == RR_OK) {
			rr_server_test_writer_hold(srv, (now_us / 25000u) % 2u == 0);
		}
#endif

		uint64_t applied = rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID);
		size_t done = 0;

		while (done < open && window[done] <= applied) {
			done++;
		}

		if (done > 0) {
			ack_t a;

			memmove(window, window + done, (open - done) * sizeof(window[0]));
			open -= done;
			commits += done;
			a.applied = applied;
			a.commits = commits;

			if (write(fd, &a, sizeof(a)) != (ssize_t) sizeof(a)) {
				_exit(6);
			}
		}
	}
}

/* Read what the child acked, until at least want commits are acked. */
static int read_acks(int fd, uint64_t want, ack_t *last, int blocking)
{
	ack_t a;
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	for (;;) {
		ssize_t n = read(fd, &a, sizeof(a));

		if (n == (ssize_t) sizeof(a)) {
			*last = a;
		} else if (n == 0 || (n < 0 && !blocking)) {
			return 0;
		} else if (n > 0) {
			CHECK(0);
		}

		if (blocking && last->commits >= want) {
			return 0;
		}

		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < 60000000u);
	}
}

static int count_visit_total;
static int files_seen; /* segment files after the last verify */

typedef struct count_ctx {
	uint64_t records;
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
	count_visit_total++;
	return RR_OK;
}

/* Recover in the parent, then compare the checkpoint and the segment files with the acks. */
static int verify(uint64_t acked_commits, uint64_t acked_index, uint64_t *total_messages)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	rr_meta_t m;
	count_ctx_t c = {0};
	uint32_t topic_id = 0;

	make_config(&cfg);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK && srv != NULL);
	CHECK(rr_server_is_leader(srv, RR_GROUP_DEFAULT_ID));

	/* Create may return before the entries past the synced mark are synced again and applied. */
	uint64_t first_applied = rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID);
	uint64_t applied = first_applied;
	uint64_t ticks = 0;
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (applied < acked_index) {
		CHECK(rr_server_tick(srv) == RR_OK);
		ticks++;
		applied = rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK);

		if (applied < acked_index && now - start >= 10000000u) {
			fprintf(stderr, "applied %llu < acked %llu after %llu ticks (10 s)\n",
			        (unsigned long long) applied, (unsigned long long) acked_index,
			        (unsigned long long) ticks);
			rr_server_destroy(srv);
			return 1;
		}
	}

	printf("verify: applied at create %llu, acked %llu, ticks %llu\n",
	       (unsigned long long) first_applied, (unsigned long long) acked_index,
	       (unsigned long long) ticks);

	if (acked_commits > 0) {
		CHECK(rr_server_topic_find(srv, TOPIC_NAME, &topic_id) == RR_OK);
	}

	rr_server_destroy(srv);

	/* A clean stop saved a checkpoint that matches the segment files. */
	CHECK(rr_meta_load(GROUP_DIR, 1, &m) == RR_OK);

	if (acked_commits > 0) {
		const rr_meta_topic_t *t = rr_meta_find_topic(&m, topic_id);

		CHECK(t != NULL);
		*total_messages = t->next_seq - 1u;
	} else {
		*total_messages = 0;
	}

	rr_meta_free(&m);

	if (acked_commits > 0) {
		count_visit_total = 0;
		CHECK(rr_dir_list(TOPIC_DIR, count_parts, &c) == RR_OK);
		CHECK(c.bad == 0);
		CHECK(count_visit_total >= (int) PARTITIONS);
		CHECK(c.records == *total_messages);
		files_seen = count_visit_total;
	}

	return 0;
}

static int test_kill_and_recover(void)
{
	uint64_t acked_total = 0;
	uint64_t total_messages = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);

	for (uint32_t round = 0; round < ROUNDS; round++) {
		int fds[2];
		ack_t last = {0, 0};
		uint64_t want = 10u + ((uint64_t) round * 37u) % 90u;
		struct timespec jitter = {0, (long) (((uint64_t) round * 7919u) % 5000u) * 1000L};

		CHECK(pipe(fds) == 0);

		pid_t pid = fork();

		CHECK(pid >= 0);

		if (pid == 0) {
			close(fds[0]);
			child_main(fds[1], round);
			_exit(7);
		}

		close(fds[1]);
		CHECK(read_acks(fds[0], want, &last, 1) == 0);
		nanosleep(&jitter, NULL);
		CHECK(kill(pid, SIGKILL) == 0);

		int status = 0;

		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);

		/* Take the acks that were written before the kill. */
		CHECK(read_acks(fds[0], 0, &last, 0) == 0);
		close(fds[0]);

		/* Every earlier message and every acked commit of this round must survive. */
		acked_total = total_messages + last.commits;
		CHECK(verify(acked_total, last.applied, &total_messages) == 0);
		CHECK(total_messages >= acked_total);
		printf("round %u: acked %llu, messages on disk %llu\n", round,
		       (unsigned long long) last.commits, (unsigned long long) total_messages);
	}

	/* Every round wrote more than SEGMENT_BYTES, so the partitions rolled and the kills met rolls.
	 */
	CHECK(files_seen > (int) PARTITIONS);
	printf("segment files after the last round: %d\n", files_seen);
	return 0;
}

int main(void)
{
	CHECK(test_kill_and_recover() == 0);
	clean();
	printf("server_crash ok\n");
	return 0;
}
