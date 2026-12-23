/* SPDX-License-Identifier: AGPL-3.0-only */

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "ratchet/core/log.h"
#include "ratchet/format/principal_hash.h"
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

#define ROOT "test_server_crash_prepare.d"
#define TXLOG ROOT "/txlog"
#define GROUP_DIR TXLOG "/1"
#define TOPICS ROOT "/topics"
#define TOPIC_NAME "crashprep"
#define TOPIC_DIR TOPICS "/1/" TOPIC_NAME

#define ROUNDS 4u
#define WINDOW 16u
#define PARTITIONS 2u
#define VALUE_BYTES 1024u
#define ACKED_MAX 4096u
#define PRINCIPAL "spiffe://test/crash-prepare"

/* One prepare of the child that is applied: its transaction id and the count so far. */
typedef struct ack {
	uint64_t index;
	uint64_t count;
} ack_t;

_Static_assert(sizeof(ack_t) == 16, "an ack must fit one atomic pipe write");

static uint64_t acked[ACKED_MAX];
static size_t acked_count;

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
	snprintf(cfg->global.txlog_dir, sizeof(cfg->global.txlog_dir), "%s", TXLOG);
	snprintf(cfg->global.data_dir, sizeof(cfg->global.data_dir), "%s", TOPICS);
	cfg->global.encryption_enabled = false;
	cfg->topic_defaults.encryption_enabled = false;
	cfg->global.txlog_file_bytes = 1ull << 20;
	cfg->global.checkpoint_interval_ms = 1000;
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

/* One message in the form rr_server_prepare_encoded takes: the payload without its fixed head. */
static rr_status_t prepare_one(rr_server_t *srv, uint32_t topic_id, uint64_t txn_seq,
                               uint64_t *index)
{
	static uint8_t value[VALUE_BYTES];
	static uint8_t buf[VALUE_BYTES + 256u];
	rr_txn_msg_t m = {0};
	rr_txn_payload_t p = {0};
	size_t len = 0;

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

	if (rr_txn_payload_encode(&p, buf, sizeof(buf), &len) != RR_OK) {
		return RR_ERR_INVALID;
	}

	return rr_server_prepare_encoded(srv, RR_GROUP_DEFAULT_ID, PRINCIPAL, 1, txn_seq, 1,
	                                 buf + RR_TXN_PAYLOAD_FIXED_BYTES,
	                                 len - RR_TXN_PAYLOAD_FIXED_BYTES, index);
}

/* The child: recover, then prepare with a window of open entries until the parent kills it. */
static void child_main(int fd, uint32_t round)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	uint32_t topic_id = 0;
	uint64_t window[WINDOW];
	size_t open = 0;
	uint64_t count = 0;
	uint64_t next_seq = ((uint64_t) round + 1u) * 1000000u;

	make_config(&cfg);

	if (rr_server_create(&cfg, &srv) != RR_OK) {
		_exit(2);
	}

	if (rr_server_topic_find(srv, TOPIC_NAME, &topic_id) != RR_OK) {
		rr_server_topic_spec_t spec = {.name = TOPIC_NAME, .partition_count = PARTITIONS};
		uint64_t index = 0;

		if (rr_server_topic_create(srv, &spec, &topic_id, &index) != RR_OK ||
		    run_topic(srv, index, topic_id) != 0) {
			_exit(3);
		}
	}

	for (;;) {
		while (open < WINDOW) {
			uint64_t index = 0;
			rr_status_t st = prepare_one(srv, topic_id, next_seq, &index);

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

		uint64_t applied = rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID);
		size_t done = 0;

		while (done < open && window[done] <= applied) {
			ack_t a = {.index = window[done], .count = ++count};

			if (write(fd, &a, sizeof(a)) != (ssize_t) sizeof(a)) {
				_exit(6);
			}

			done++;
		}

		memmove(window, window + done, (open - done) * sizeof(window[0]));
		open -= done;
	}
}

/* Take every ack in the pipe. With blocking set, wait until want prepares are acked in all. */
static int read_acks(int fd, uint64_t want, int blocking)
{
	ack_t a;
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	for (;;) {
		ssize_t n = read(fd, &a, sizeof(a));

		if (n == (ssize_t) sizeof(a)) {
			CHECK(acked_count < ACKED_MAX);
			acked[acked_count++] = a.index;
		} else if (n == 0 || (n < 0 && !blocking)) {
			return 0;
		} else if (n > 0) {
			CHECK(0);
		}

		if (blocking && acked_count >= want) {
			return 0;
		}

		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < 60000000u);
	}
}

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
	return RR_OK;
}

static int count_records(uint64_t *records)
{
	count_ctx_t c = {0};

	CHECK(rr_dir_list(TOPIC_DIR, count_parts, &c) == RR_OK);
	CHECK(c.bad == 0);
	*records = c.records;
	return 0;
}

/* Recover in the parent. Every acked prepare is in the table and nothing is written yet. */
static int verify_prepared(uint64_t *prepared_total)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	rr_meta_t m;
	uint64_t records = 0;
	uint64_t barrier = 0;

	make_config(&cfg);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK && srv != NULL);
	CHECK(rr_server_is_leader(srv, RR_GROUP_DEFAULT_ID));

	/* The create may stop its replay early. An abort of nothing waits behind every prepare. */
	CHECK(rr_server_decide(srv, RR_GROUP_DEFAULT_ID, false, 0, 2, 1, &barrier) == RR_OK);
	CHECK(run_to(srv, barrier) == 0);
	rr_server_destroy(srv);
	CHECK(rr_meta_load(GROUP_DIR, 1, &m) == RR_OK);
	CHECK(m.prepared_count >= acked_count);

	for (size_t i = 0; i < acked_count; i++) {
		int found = 0;

		for (size_t j = 0; j < m.prepared_count; j++) {
			if (m.prepared[j].index == acked[i]) {
				found = 1;
				uint8_t want[RR_PRINCIPAL_HASH_BYTES];

				CHECK(rr_principal_hash((const uint8_t *) PRINCIPAL, strlen(PRINCIPAL), want) ==
				      RR_OK);
				CHECK(memcmp(m.prepared[j].owner, want, sizeof(want)) == 0);
			}
		}

		CHECK(found);
	}

	*prepared_total = m.prepared_count;
	rr_meta_free(&m);

	if (acked_count > 0) {
		CHECK(count_records(&records) == 0 && records == 0);
	}

	return 0;
}

/* Commit the even rows and abort the odd rows of the table, then count what reached the topic. */
static int decide_all(uint64_t prepared_total)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	rr_meta_t m;
	uint64_t last = 0;
	uint64_t committed = 0;
	uint64_t records = 0;

	CHECK(rr_meta_load(GROUP_DIR, 1, &m) == RR_OK);
	CHECK(m.prepared_count == prepared_total);

	make_config(&cfg);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK && srv != NULL);

	for (size_t i = 0; i < m.prepared_count; i++) {
		bool commit = (i % 2u) == 0;
		uint64_t index = 0;

		CHECK(rr_server_decide(srv, RR_GROUP_DEFAULT_ID, commit, m.prepared[i].index, 2,
		                       5000000u + i, &index) == RR_OK);
		committed += commit ? 1u : 0u;
		last = index;
	}

	CHECK(run_to(srv, last) == 0);
	rr_server_destroy(srv);
	rr_meta_free(&m);

	CHECK(rr_meta_load(GROUP_DIR, 1, &m) == RR_OK);
	CHECK(m.prepared_count == 0);
	CHECK(m.decided_count == prepared_total);
	rr_meta_free(&m);

	CHECK(count_records(&records) == 0);
	CHECK(records == committed);
	return 0;
}

static int test_kill_after_prepare(void)
{
	uint64_t prepared_total = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);

	for (uint32_t round = 0; round < ROUNDS; round++) {
		int fds[2];
		uint64_t want = acked_count + 10u + ((uint64_t) round * 37u) % 60u;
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
		CHECK(read_acks(fds[0], want, 1) == 0);
		nanosleep(&jitter, NULL);
		CHECK(kill(pid, SIGKILL) == 0);

		int status = 0;

		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
		CHECK(read_acks(fds[0], 0, 0) == 0);
		close(fds[0]);
		CHECK(verify_prepared(&prepared_total) == 0);
		printf("round %u: acked %zu, prepared after restart %llu\n", round, acked_count,
		       (unsigned long long) prepared_total);
	}

	CHECK(decide_all(prepared_total) == 0);
	return 0;
}

int main(void)
{
	CHECK(test_kill_after_prepare() == 0);
	clean();
	printf("server_crash_prepare ok\n");
	return 0;
}
