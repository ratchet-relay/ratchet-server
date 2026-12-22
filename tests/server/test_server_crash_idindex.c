/* SPDX-License-Identifier: AGPL-3.0-only */

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "ratchet/core/log.h"
#include "ratchet/format/record.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/server/server.h"
#include "ratchet/storage/idindex.h"
#include "ratchet/storage/segment.h"
#include "ratchet/storage/segment_files.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "test_server_crash_idindex.d"
#define TXLOG ROOT "/txlog"
#define GROUP_DIR TXLOG "/1"
#define TOPICS ROOT "/topics"
#define TOPIC_NAME "ids"
#define TOPIC_DIR TOPICS "/1/" TOPIC_NAME

#define ROUNDS 24u
#define ID_SPAN 100000u
#define VALUE_BYTES 4096u
#define SEGMENT_BYTES (16u * 1024u)
#define MAX_RECOMMIT (ROUNDS * 64u)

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

static uint32_t checkpoint_ms = 20;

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
	cfg->global.checkpoint_interval_ms = checkpoint_ms;
	cfg->global.txlog_retain_bytes = 0;
	rr_log_set_level(RR_LOG_ERROR);
}

static int run_to(rr_server_t *srv, uint64_t index)
{
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	/* The files are read next: the store and the writers have the entry in them. */
	while (rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID) < index ||
	       rr_server_written_index(srv, RR_GROUP_DEFAULT_ID) < index) {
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

static void set_id(rr_txn_msg_t *m, uint64_t id)
{
	for (size_t i = 0; i < 8; i++) {
		m->rec.idem_key[i] = (uint8_t) (id >> (8u * i));
	}

	m->rec.idem_key[8] = 0xab;
}

static uint8_t value_bytes[VALUE_BYTES];

static rr_status_t commit_ids(rr_server_t *srv, uint32_t topic_id, const uint64_t *ids,
                              size_t count, uint64_t txn_seq, uint64_t *index)
{
	static rr_txn_msg_t msgs[MAX_RECOMMIT];
	rr_txn_payload_t p = {0};

	memset(msgs, 0, sizeof(msgs));

	for (size_t i = 0; i < count; i++) {
		set_id(&msgs[i], ids[i]);
		msgs[i].topic_id = topic_id;
		msgs[i].rec.value = value_bytes;
		msgs[i].rec.value_len = sizeof(value_bytes);
	}

	p.producer_id = 1;
	p.txn_seq = txn_seq;
	p.msgs = msgs;
	p.msg_count = (uint32_t) count;
	return rr_server_commit(srv, RR_GROUP_DEFAULT_ID, &p, index);
}

/* The child: publish ids of this round one by one and report each applied one, until killed. */
static void child_main(int fd, uint32_t round)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	rr_server_topic_spec_t spec = {
	    .name = TOPIC_NAME, .partition_count = 1, .segment_bytes = SEGMENT_BYTES};
	uint32_t topic_id = 0;
	uint64_t index = 0;

	make_config(&cfg);
	memset(value_bytes, (int) round, sizeof(value_bytes));

	if (rr_server_create(&cfg, &srv) != RR_OK) {
		_exit(2);
	}

	if (rr_server_topic_find(srv, TOPIC_NAME, &topic_id) != RR_OK) {
		if (rr_server_topic_create(srv, &spec, &topic_id, &index) != RR_OK ||
		    run_topic(srv, index, topic_id) != 0) {
			_exit(3);
		}
	}

	for (uint32_t i = 0;; i++) {
		uint64_t id = (uint64_t) (round + 1u) * ID_SPAN + i;
		uint32_t done = i + 1u;
		rr_status_t st =
		    commit_ids(srv, topic_id, &id, 1, ((uint64_t) round + 1u) * ID_SPAN + i, &index);

		if (st != RR_OK || run_to(srv, index) != 0 ||
		    write(fd, &done, sizeof(done)) != sizeof(done)) {
			_exit(4);
		}
	}
}

#define PART_DIR TOPIC_DIR "/00000"

typedef struct list_ctx {
	uint64_t records;
	uint64_t newest_base;
	uint32_t sealed[2048];
	uint32_t count;
	int bad;
	uint64_t seen[4096];
	uint64_t seen_base[4096];
	uint32_t nseen;
} list_ctx_t;

static rr_status_t list_files(const char *name, void *ctx)
{
	list_ctx_t *c = ctx;
	uint64_t base = 0;
	char path[256];
	rr_segment_reader_t *r = NULL;
	rr_block_view_t v;
	bool got = true;

	if (!rr_segment_file_parse(name, &base)) {
		return RR_OK;
	}

	snprintf(path, sizeof(path), "%s/%s", PART_DIR, name);

	rr_status_t st = rr_segment_reader_open(path, NULL, &r);

	if (st != RR_OK) {
		fprintf(stderr, "%s: open failed, status %d\n", path, (int) st);
		c->bad = 1;
		return RR_OK;
	}

	while (got) {
		st = rr_segment_reader_next(r, &v, &got);

		if (st != RR_OK) {
			fprintf(stderr, "%s: block read failed, status %d, after %llu records\n", path,
			        (int) st, (unsigned long long) c->records);
			c->bad = 1;
			break;
		}

		if (got) {
			size_t off = 0;

			c->records += v.hdr.record_count;

			for (uint32_t k = 0; k < v.hdr.record_count && c->nseen < 4096u; k++) {
				rr_record_t rec;
				size_t used = 0;
				uint64_t id = 0;

				if (rr_record_decode(v.records + off, v.records_len - off, &rec, &used) != RR_OK) {
					fprintf(stderr, "%s: record %u of a block does not decode\n", path, k);
					c->bad = 1;
					break;
				}

				for (size_t b = 0; b < 8; b++) {
					id |= (uint64_t) rec.idem_key[b] << (8u * b);
				}

				for (uint32_t m = 0; m < c->nseen; m++) {
					if (c->seen[m] == id) {
						fprintf(stderr, "id %llu is in the files at base %llu and base %llu\n",
						        (unsigned long long) id, (unsigned long long) c->seen_base[m],
						        (unsigned long long) base);
					}
				}

				c->seen[c->nseen] = id;
				c->seen_base[c->nseen++] = base;
				off += used;
			}
		}
	}

	rr_segment_reader_close(r);

	if (c->count < sizeof(c->sealed) / sizeof(c->sealed[0])) {
		c->sealed[c->count++] = (uint32_t) base;
	}

	if (base > c->newest_base) {
		c->newest_base = base;
	}

	return RR_OK;
}

/* The sealed files that have no index file yet. */
static uint32_t missing_indexes(const list_ctx_t *c)
{
	uint32_t missing = 0;

	for (uint32_t i = 0; i < c->count; i++) {
		char path[256];
		rr_path_kind_t kind = RR_PATH_OTHER;

		if (c->sealed[i] != c->newest_base &&
		    (rr_idindex_path(TOPIC_DIR, 0, c->sealed[i], path, sizeof(path)) != RR_OK ||
		     rr_path_kind(path, &kind) != RR_OK || kind != RR_PATH_FILE)) {
			missing++;
		}
	}

	return missing;
}

/* Sealed files get their index files from the index thread, at a later tick. */
static int wait_indexes(rr_server_t *srv, const list_ctx_t *c)
{
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (missing_indexes(c) != 0) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < 10000000u);
	}

	return 0;
}

/* Every file but the newest is sealed after the restart and must have an index file. */
static int check_indexes(const list_ctx_t *c)
{
	for (uint32_t i = 0; i < c->count; i++) {
		char path[256];
		rr_path_kind_t kind = RR_PATH_OTHER;

		if (c->sealed[i] == c->newest_base) {
			continue;
		}

		CHECK(rr_idindex_path(TOPIC_DIR, 0, c->sealed[i], path, sizeof(path)) == RR_OK);

		if (rr_path_kind(path, &kind) != RR_OK || kind != RR_PATH_FILE) {
			fprintf(stderr, "%s: no index file for a sealed segment\n", path);
		}

		CHECK(rr_path_kind(path, &kind) == RR_OK && kind == RR_PATH_FILE);
	}

	return 0;
}

static int verify(const uint32_t *acked, uint32_t rounds, uint64_t acked_total)
{
	static rr_config_t cfg;
	static uint64_t ids[MAX_RECOMMIT];
	rr_server_t *srv = NULL;
	uint32_t topic_id = 0;
	uint64_t index = 0;
	static uint64_t barrier_id = 1ull << 40;
	list_ctx_t start = {0};
	list_ctx_t before = {0};
	list_ctx_t after = {0};
	size_t count = 0;

	make_config(&cfg);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK && srv != NULL);
	CHECK(rr_server_is_leader(srv, RR_GROUP_DEFAULT_ID));
	CHECK(rr_server_topic_find(srv, TOPIC_NAME, &topic_id) == RR_OK);

	/* Real writer threads still write the replayed entries after the create. */
	CHECK(run_to(srv, rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID)) == 0);
	CHECK(rr_dir_list(PART_DIR, list_files, &start) == RR_OK);
	CHECK(start.bad == 0);
	CHECK(wait_indexes(srv, &start) == 0);
	CHECK(check_indexes(&start) == 0);

	/* A new id waits behind every entry that the killed child had proposed, so they are applied. */
	barrier_id++;
	memset(value_bytes, 0x55, sizeof(value_bytes));
	CHECK(commit_ids(srv, topic_id, &barrier_id, 1, barrier_id, &index) == RR_OK);
	CHECK(run_to(srv, index) == 0);
	CHECK(rr_dir_list(PART_DIR, list_files, &before) == RR_OK);
	CHECK(before.bad == 0 && before.records > acked_total);

	for (uint32_t r = 0; r < rounds; r++) {
		for (uint32_t i = 0; i < acked[r] && count < MAX_RECOMMIT; i++) {
			ids[count++] = (uint64_t) (r + 1u) * ID_SPAN + i;
		}
	}

	/* Every acked id again: each is a repeat and is dropped, so no record is added. */
	memset(value_bytes, 0x77, sizeof(value_bytes));
	CHECK(commit_ids(srv, topic_id, ids, count, 999999u, &index) == RR_OK);
	CHECK(run_to(srv, index) == 0);
	CHECK(rr_dir_list(PART_DIR, list_files, &after) == RR_OK);
	if (after.bad != 0 || after.records != before.records) {
		fprintf(stderr, "bad %d before %llu after %llu newest %llu recommitted %zu\n", after.bad,
		        (unsigned long long) before.records, (unsigned long long) after.records,
		        (unsigned long long) after.newest_base, count);
	}

	CHECK(after.bad == 0 && after.records == before.records);
	CHECK(wait_indexes(srv, &after) == 0 && check_indexes(&after) == 0);

	rr_server_destroy(srv);
	return 0;
}

static int test_kill_around_roll(void)
{
	uint32_t acked[ROUNDS] = {0};
	uint64_t acked_total = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);

	for (uint32_t round = 0; round < ROUNDS; round++) {
		int fds[2];
		int status = 0;
		uint32_t seen = 0;
		uint32_t target = 6u + (round * 7u) % 23u;
		struct timespec jitter = {0, (long) (((uint64_t) round * 1973u) % 30000u) * 1000L};

		/* Odd rounds checkpoint often, even rounds never, so replay covers a long tail. */
		checkpoint_ms = (round % 2u) != 0 ? 20u : 3600000u;
		CHECK(pipe(fds) == 0);

		pid_t pid = fork();

		CHECK(pid >= 0);

		if (pid == 0) {
			close(fds[0]);
			child_main(fds[1], round);
			_exit(9);
		}

		close(fds[1]);

		while (seen < target) {
			CHECK(read(fds[0], &seen, sizeof(seen)) == sizeof(seen));
		}

		nanosleep(&jitter, NULL);
		CHECK(kill(pid, SIGKILL) == 0);
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
		close(fds[0]);

		acked[round] = seen;
		acked_total += seen;
		CHECK(verify(acked, round + 1u, acked_total) == 0);
	}

	printf("%u rounds, %llu acked ids all found as repeats\n", ROUNDS,
	       (unsigned long long) acked_total);
	return 0;
}

int main(void)
{
	CHECK(test_kill_around_roll() == 0);
	clean();
	printf("server_crash_idindex ok\n");
	return 0;
}
