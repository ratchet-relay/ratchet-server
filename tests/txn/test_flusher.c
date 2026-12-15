/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/core/macros.h"
#include "ratchet/format/file_header.h"
#include "ratchet/format/synced_mark.h"
#include "ratchet/format/txn_payload.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/cond.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/platform/thread.h"
#include "ratchet/storage/storage_test.h"
#include "ratchet/storage/txlog.h"
#include "ratchet/txn/flusher.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR_NAME "test_flusher.d"
#define GROUP 3u
#define PRODUCERS 4
#define PER_PRODUCER 50
#define TOTAL (PRODUCERS * PER_PRODUCER)
#define PAYLOAD_MAX 128u

static rr_status_t unlink_visit(const char *name, void *ctx)
{
	char path[256];

	(void) ctx;
	snprintf(path, sizeof(path), "%s/%s", DIR_NAME, name);
	return rr_file_unlink(path);
}

static void clean(void)
{
	if (rr_dir_list(DIR_NAME, unlink_visit, NULL) == RR_OK) {
		rr_dir_remove(DIR_NAME);
	}
}

static rr_txlog_t *open_log(void)
{
	rr_txlog_config_t cfg = {0};
	rr_txlog_t *log = NULL;

	cfg.dir = DIR_NAME;
	cfg.group_id = GROUP;

	if (rr_txlog_open(&cfg, &log) != RR_OK) {
		return NULL;
	}

	return log;
}

typedef struct tracker {
	rr_txlog_t *log;
	atomic_int done_count;
	atomic_int early; /* done ran before the entry was durable */
	atomic_int failed;
} tracker_t;

typedef struct job {
	rr_flush_req_t req;
	uint8_t bytes[PAYLOAD_MAX];
	tracker_t *tr;
	rr_status_t result;
	atomic_bool finished; /* set last by done: result and the request are then safe to read */
} job_t;

static void on_done(rr_flush_req_t *req, rr_status_t st)
{
	job_t *j = req->ctx;
	tracker_t *tr = j->tr;

	j->result = st;

	if (st == RR_OK && rr_txlog_synced_index(tr->log) < req->index) {
		atomic_fetch_add(&tr->early, 1);
	}

	if (st != RR_OK) {
		atomic_fetch_add(&tr->failed, 1);
	}

	/* A waiter may reuse the job once either signal is seen: touch only the tracker after. */
	atomic_store(&j->finished, true);
	atomic_fetch_add(&tr->done_count, 1);
}

static int job_init(job_t *j, tracker_t *tr, uint64_t producer, uint64_t seq, uint64_t term)
{
	rr_txn_msg_t msg;
	rr_txn_payload_t p = {0};
	size_t len = 0;

	memset(j, 0, sizeof(*j));
	memset(&msg, 0, sizeof(msg));
	msg.topic_id = 1;
	msg.rec.payload_tag = 5;
	memset(msg.rec.idem_key, (int) (seq & 0xFFu) | 1, RR_IDEM_KEY_BYTES);
	msg.rec.value = (const uint8_t *) "payload";
	msg.rec.value_len = 7;
	p.producer_id = producer;
	p.txn_seq = seq;
	p.commit_ts_us = 1000;
	p.msgs = &msg;
	p.msg_count = 1;

	if (rr_txn_payload_encode(&p, j->bytes, sizeof(j->bytes), &len) != RR_OK) {
		return 1;
	}

	j->tr = tr;
	j->req.kind = RR_TXLOG_COMMIT;
	j->req.term = term;
	j->req.payload = j->bytes;
	j->req.payload_len = (uint32_t) len;
	j->req.done = on_done;
	j->req.ctx = j;
	return 0;
}

typedef struct producer {
	rr_flusher_t *f;
	job_t *jobs;
	int ok;
} producer_t;

static void *producer_main(void *arg)
{
	producer_t *p = arg;

	p->ok = 1;

	for (int i = 0; i < PER_PRODUCER; i++) {
		if (rr_flusher_submit(p->f, &p->jobs[i].req) != RR_OK) {
			p->ok = 0;
		}
	}

	return NULL;
}

static int test_basic(void)
{
	clean();

	rr_txlog_t *log = open_log();
	tracker_t tr = {0};
	job_t j;
	rr_flusher_t *f = NULL;

	CHECK(log != NULL);
	tr.log = log;
	CHECK(job_init(&j, &tr, 77, 9, 4) == 0);

	rr_flusher_config_t cfg = {0};

	cfg.log = log;
	CHECK(rr_flusher_start(&cfg, &f) == RR_OK);
	CHECK(rr_flusher_synced_index(f) == 0);
	CHECK(rr_flusher_submit(f, &j.req) == RR_OK);
	CHECK(rr_flusher_wait_synced(f, 1) == RR_OK);
	CHECK(rr_flusher_synced_index(f) == 1);
	rr_flusher_stop(f);

	CHECK(atomic_load(&tr.done_count) == 1 && j.result == RR_OK && atomic_load(&tr.early) == 0);
	CHECK(j.req.index == 1);
	CHECK(rr_txlog_synced_index(log) == 1 && rr_txlog_last_term(log) == 4);

	rr_txlog_buf_t buf = {0};
	rr_txlog_entry_t e;
	rr_txn_reader_t r;
	rr_txn_msg_t m;

	CHECK(rr_txlog_read(log, 1, &buf, &e) == RR_OK && e.kind == RR_TXLOG_COMMIT && e.term == 4);
	CHECK(e.payload_len == j.req.payload_len && memcmp(e.payload, j.bytes, e.payload_len) == 0);
	CHECK(rr_txn_reader_open(e.payload, e.payload_len, &r) == RR_OK);
	CHECK(r.producer_id == 77 && r.txn_seq == 9 && r.commit_ts_us == 1000);
	CHECK(rr_txn_reader_next(&r, &m) == RR_OK && m.topic_id == 1 && m.rec.value_len == 7);
	CHECK(rr_txn_reader_finish(&r) == RR_OK);
	rr_txlog_buf_free(&buf);
	rr_txlog_close(log);
	return 0;
}

static job_t all_jobs[PRODUCERS][PER_PRODUCER];

static int test_concurrent(void)
{
	clean();

	rr_txlog_t *log = open_log();
	tracker_t tr = {0};
	rr_flusher_t *f = NULL;
	rr_thread_t th[PRODUCERS];
	producer_t pr[PRODUCERS];

	CHECK(log != NULL);
	tr.log = log;

	rr_flusher_config_t cfg = {0};

	cfg.log = log;
	CHECK(rr_flusher_start(&cfg, &f) == RR_OK);

	for (int p = 0; p < PRODUCERS; p++) {
		for (int i = 0; i < PER_PRODUCER; i++) {
			CHECK(job_init(&all_jobs[p][i], &tr, (uint64_t) p + 1, (uint64_t) i + 1, 1) == 0);
		}

		pr[p].f = f;
		pr[p].jobs = all_jobs[p];
		pr[p].ok = 0;
		CHECK(rr_thread_create(&th[p], producer_main, &pr[p]) == RR_OK);
	}

	for (int p = 0; p < PRODUCERS; p++) {
		CHECK(rr_thread_join(&th[p], NULL) == RR_OK && pr[p].ok == 1);
	}

	CHECK(rr_flusher_wait_synced(f, TOTAL) == RR_OK);
	rr_flusher_stop(f);
	CHECK(atomic_load(&tr.done_count) == TOTAL && atomic_load(&tr.failed) == 0);
	CHECK(atomic_load(&tr.early) == 0);
	CHECK(rr_txlog_last_index(log) == TOTAL && rr_txlog_synced_index(log) == TOTAL);

	uint64_t next_seq[PRODUCERS + 1] = {0};
	rr_txlog_buf_t buf = {0};

	for (uint64_t idx = 1; idx <= TOTAL; idx++) {
		rr_txlog_entry_t e;
		rr_txn_reader_t r;

		CHECK(rr_txlog_read(log, idx, &buf, &e) == RR_OK);
		CHECK(rr_txn_reader_open(e.payload, e.payload_len, &r) == RR_OK);
		CHECK(r.producer_id >= 1 && r.producer_id <= PRODUCERS);
		CHECK(r.txn_seq == ++next_seq[r.producer_id]);
	}

	rr_txlog_buf_free(&buf);
	rr_txlog_close(log);
	return 0;
}

static int test_invalid(void)
{
	clean();

	rr_txlog_t *log = open_log();
	tracker_t tr = {0};
	job_t bad_kind;
	job_t bad_index;
	job_t good;
	job_t old_term;
	rr_flusher_t *f = NULL;

	CHECK(log != NULL);
	tr.log = log;
	CHECK(job_init(&bad_kind, &tr, 1, 1, 2) == 0);
	CHECK(job_init(&bad_index, &tr, 1, 2, 2) == 0);
	CHECK(job_init(&good, &tr, 1, 3, 2) == 0);
	CHECK(job_init(&old_term, &tr, 1, 4, 1) == 0);
	bad_kind.req.kind = 99;
	bad_index.req.expected_index = 5;
	good.req.expected_index = 1;

	rr_flusher_config_t cfg = {0};

	cfg.log = log;
	CHECK(rr_flusher_start(&cfg, &f) == RR_OK);
	CHECK(rr_flusher_submit(f, &bad_kind.req) == RR_OK);
	CHECK(rr_flusher_submit(f, &bad_index.req) == RR_OK);
	CHECK(rr_flusher_submit(f, &good.req) == RR_OK);
	CHECK(rr_flusher_submit(f, &old_term.req) == RR_OK);
	rr_flusher_stop(f);

	CHECK(atomic_load(&tr.done_count) == 4);
	CHECK(bad_kind.result == RR_ERR_INVALID && bad_index.result == RR_ERR_INVALID);
	CHECK(old_term.result == RR_ERR_INVALID);
	CHECK(good.result == RR_OK && good.req.index == 1);
	CHECK(rr_txlog_last_index(log) == 1);
	rr_txlog_close(log);
	return 0;
}

static int test_start_rejects(void)
{
	clean();

	rr_txlog_t *log = open_log();
	rr_flusher_t *f = NULL;
	rr_flusher_config_t none = {0};

	CHECK(log != NULL);
	CHECK(rr_flusher_start(&none, &f) == RR_ERR_INVALID);
	rr_txlog_close(log);
	return 0;
}

static void pause_ms(uint64_t ms)
{
	rr_mutex_t mu;
	rr_cond_t cv;

	if (rr_mutex_init(&mu) != RR_OK || rr_cond_init(&cv) != RR_OK) {
		return;
	}

	if (rr_mutex_lock(&mu) == RR_OK) {
		rr_status_t st = rr_cond_timedwait(&cv, &mu, ms);

		(void) st;
		st = rr_mutex_unlock(&mu);
		(void) st;
	}

	rr_cond_destroy(&cv);
	rr_mutex_destroy(&mu);
}

/* With a 60 s poll, only the wake-up can finish a request inside 5 s. */
static int test_wake_without_poll(void)
{
	clean();

	rr_txlog_t *log = open_log();
	tracker_t tr = {0};
	job_t j;
	rr_flusher_t *f = NULL;
	uint64_t start;
	uint64_t now;

	CHECK(log != NULL);
	tr.log = log;
	CHECK(job_init(&j, &tr, 1, 1, 1) == 0);

	rr_flusher_config_t cfg = {0};

	cfg.log = log;
	cfg.idle_poll_ms = 60000;
	CHECK(rr_flusher_start(&cfg, &f) == RR_OK);
	pause_ms(200);
	CHECK(rr_clock_realtime_us(&start) == RR_OK);
	CHECK(rr_flusher_submit(f, &j.req) == RR_OK);

	do {
		pause_ms(5);
		CHECK(rr_clock_realtime_us(&now) == RR_OK);
	} while (atomic_load(&tr.done_count) == 0 && now - start < 5000000u);

	CHECK(atomic_load(&tr.done_count) == 1 && j.result == RR_OK);
	rr_flusher_stop(f);
	rr_txlog_close(log);
	return 0;
}

static rr_status_t flush_sync(rr_flusher_t *f, rr_flush_req_t *req)
{
	job_t *j = req->ctx;

	j->result = RR_ERR_TIMEOUT;

	rr_status_t st = rr_flusher_submit(f, req);

	if (st != RR_OK) {
		return st;
	}

	while (atomic_load(&j->tr->done_count) == 0) {
		pause_ms(1);
	}

	atomic_store(&j->tr->done_count, 0);
	return j->result;
}

/* Flip a bit in the CRC or tag of the newest entry of the one log file. */
static int damage_last_entry(rr_txlog_t *log)
{
	char path[256];
	rr_file_t file;
	uint8_t b = 0;
	size_t got = 0;
	uint64_t at = rr_txlog_active_bytes(log) - 3u;

	snprintf(path, sizeof(path), "%s/log-%020llu.bin", DIR_NAME, 1ull);
	CHECK(rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE, &file) == RR_OK);
	CHECK(rr_file_pread(&file, &b, 1, at, &got) == RR_OK && got == 1);
	b ^= 0x01;
	CHECK(rr_file_pwrite(&file, &b, 1, at) == RR_OK);
	rr_file_close(&file);

	return 0;
}

static int test_truncate_and_read(void)
{
	clean();

	rr_txlog_t *log = open_log();
	tracker_t tr = {0};
	job_t jobs[5];
	rr_flusher_t *f = NULL;

	CHECK(log != NULL);
	tr.log = log;

	rr_flusher_config_t cfg = {0};

	cfg.log = log;
	CHECK(rr_flusher_start(&cfg, &f) == RR_OK);

	for (uint64_t i = 0; i < 5; i++) {
		CHECK(job_init(&jobs[i], &tr, 1, i + 1, 1) == 0);
		CHECK(flush_sync(f, &jobs[i].req) == RR_OK && jobs[i].req.index == i + 1);
	}

	CHECK(rr_flusher_synced_index(f) == 5);

	job_t cut;
	uint8_t small[4];
	uint8_t big[PAYLOAD_MAX];

	CHECK(job_init(&cut, &tr, 1, 0, 1) == 0);
	cut.req.op = RR_FLUSH_TRUNCATE;
	cut.req.at_index = 4;
	CHECK(flush_sync(f, &cut.req) == RR_OK);
	CHECK(rr_flusher_synced_index(f) == 3);

	job_t rd;

	CHECK(job_init(&rd, &tr, 1, 0, 1) == 0);
	rd.req.op = RR_FLUSH_READ;
	rd.req.at_index = 3;
	rd.req.read_buf = big;
	rd.req.read_cap = sizeof(big);
	CHECK(flush_sync(f, &rd.req) == RR_OK);
	CHECK(rd.req.kind == RR_TXLOG_COMMIT && rd.req.term == 1);
	CHECK(rd.req.payload_len == jobs[2].req.payload_len);
	CHECK(memcmp(big, jobs[2].bytes, rd.req.payload_len) == 0);

	rd.req.read_buf = small;
	rd.req.read_cap = sizeof(small);
	CHECK(flush_sync(f, &rd.req) == RR_ERR_INVALID);
	CHECK(rd.req.payload_len == jobs[2].req.payload_len);

	rd.req.at_index = 4;
	rd.req.read_buf = big;
	rd.req.read_cap = sizeof(big);
	CHECK(flush_sync(f, &rd.req) == RR_ERR_NOT_FOUND);

	CHECK(job_init(&jobs[3], &tr, 1, 9, 2) == 0);
	jobs[3].req.expected_index = 4;
	CHECK(flush_sync(f, &jobs[3].req) == RR_OK && jobs[3].req.index == 4);
	CHECK(rr_flusher_synced_index(f) == 4);

	rr_flusher_entry_t fe;

	CHECK(rr_flusher_read_sync(f, 4, big, sizeof(big), &fe) == RR_OK && fe.term == 2);
	CHECK(fe.kind == RR_TXLOG_COMMIT && fe.payload_len == jobs[3].req.payload_len);
	CHECK(rr_flusher_read_sync(f, 4, small, sizeof(small), &fe) == RR_ERR_INVALID);
	CHECK(fe.payload_len == jobs[3].req.payload_len);
	CHECK(rr_flusher_read_sync(f, 9, big, sizeof(big), &fe) == RR_ERR_NOT_FOUND);

	uint32_t n = 0;
	uint32_t used = 0;
	uint32_t needed = 0;
	uint32_t pos = 0;
	const uint8_t *payload;
	uint8_t wide[3 * (PAYLOAD_MAX + 13)];

	CHECK(rr_flusher_read_range_sync(f, 2, 10, 0, wide, sizeof(wide), &n, &used, &needed) == RR_OK);
	CHECK(n == 3);

	for (uint32_t i = 0; i < 3; i++) {
		CHECK(rr_flusher_range_next(wide, used, &pos, &fe, &payload));
		CHECK(fe.payload_len == jobs[i + 1].req.payload_len);
		CHECK(fe.term == jobs[i + 1].req.term);
		CHECK(memcmp(payload, jobs[i + 1].bytes, fe.payload_len) == 0);
	}

	CHECK(!rr_flusher_range_next(wide, used, &pos, &fe, &payload) && pos == used);

	/* A cap that holds one entry stops the range after it. */
	uint32_t one = 13u + jobs[1].req.payload_len;

	CHECK(rr_flusher_read_range_sync(f, 2, 10, 0, big, one, &n, &used, &needed) == RR_OK);
	CHECK(n == 1 && used == one);
	CHECK(rr_flusher_read_range_sync(f, 2, 10, 0, big, one - 1, &n, &used, &needed) ==
	      RR_ERR_INVALID);
	CHECK(needed == one && n == 0);
	CHECK(rr_flusher_read_range_sync(f, 3, 1, 0, big, sizeof(big), &n, &used, &needed) == RR_OK);
	CHECK(n == 1);
	CHECK(rr_flusher_read_range_sync(f, 9, 5, 0, big, sizeof(big), &n, &used, &needed) ==
	      RR_ERR_NOT_FOUND);

	/* A limit stops the range before a later entry; a first entry above it is still read. */
	CHECK(rr_flusher_read_range_sync(f, 2, 10, one, wide, sizeof(wide), &n, &used, &needed) ==
	      RR_OK);
	CHECK(n == 1 && used == one);
	CHECK(rr_flusher_read_range_sync(f, 2, 10, 1, wide, sizeof(wide), &n, &used, &needed) == RR_OK);
	CHECK(n == 1 && used == one);

	/* Entry 4 is damaged: a range that its size stops before it never reads it. */
	uint32_t three = 13u + jobs[2].req.payload_len;

	CHECK(damage_last_entry(log) == 0);
	CHECK(rr_flusher_read_range_sync(f, 3, 10, 0, wide, sizeof(wide), &n, &used, &needed) ==
	      RR_ERR_CORRUPT);
	CHECK(rr_flusher_read_range_sync(f, 3, 10, three, wide, sizeof(wide), &n, &used, &needed) ==
	      RR_OK);
	CHECK(n == 1 && used == three);
	CHECK(rr_flusher_truncate_sync(f, 3) == RR_OK && rr_flusher_synced_index(f) == 2);
	rr_flusher_stop(f);

	CHECK(rr_txlog_last_index(log) == 2 && rr_txlog_last_term(log) == 1);
	rr_txlog_close(log);
	return 0;
}

static uint64_t mark_on_disk(void)
{
	uint64_t seq = 0;
	uint64_t index = 0;

	return rr_txlog_mark_load(DIR_NAME, GROUP, &seq, &index) == RR_OK ? index : UINT64_MAX;
}

/* Submit one entry and wait until it is durable and its reply ran. */
static int commit_one(rr_flusher_t *f, tracker_t *tr, job_t *j, uint64_t seq)
{
	CHECK(job_init(j, tr, 1, seq, 1) == 0);
	CHECK(flush_sync(f, &j->req) == RR_OK);
	return 0;
}

/* The synced mark follows mark_interval_ms: after every sync, at most once per interval, never. */
static int test_mark_interval(void)
{
	/* Longer than any uptime: the monotonic clock starts at boot, so the first mark must not wait.
	 */
	static const uint64_t intervals[3] = {0, 1ull << 50, RR_FLUSHER_MARK_OFF};

	for (size_t i = 0; i < 3; i++) {
		clean();

		rr_txlog_t *log = open_log();
		tracker_t tr = {0};
		job_t j;
		rr_flusher_t *f = NULL;
		rr_flusher_config_t cfg = {0};

		CHECK(log != NULL);
		tr.log = log;
		cfg.log = log;
		cfg.mark_interval_ms = intervals[i];
		CHECK(rr_flusher_start(&cfg, &f) == RR_OK);
		CHECK(commit_one(f, &tr, &j, 1) == 0);

		/* The first sync is marked at once unless the mark is off. */
		uint64_t want = intervals[i] == RR_FLUSHER_MARK_OFF ? 0 : 1;

		for (int t = 0; t < 1000 && mark_on_disk() != want; t++) {
			pause_ms(1);
		}

		CHECK(mark_on_disk() == want);
		CHECK(commit_one(f, &tr, &j, 2) == 0);

		/* Every sync is marked with 0; a long interval waits. */
		want = intervals[i] == 0 ? 2 : want;

		for (int t = 0; t < 1000 && mark_on_disk() != want; t++) {
			pause_ms(1);
		}

		pause_ms(50);
		CHECK(mark_on_disk() == want);

		/* A stop marks what is pending. */
		rr_flusher_stop(f);
		CHECK(rr_txlog_marked_index(log) == (intervals[i] == RR_FLUSHER_MARK_OFF ? 0u : 2u));
		CHECK(mark_on_disk() == rr_txlog_marked_index(log));
		rr_txlog_close(log);
	}

	return 0;
}

/* The committed index of the newest mark slot on disk, UINT64_MAX when there is none. */
static uint64_t committed_on_disk(void)
{
	uint8_t raw[RR_SYNCED_MARK_FILE_BYTES] = {0};
	rr_file_t file = {.fd = -1};
	size_t n = 0;
	rr_synced_mark_t best = {0};

	if (rr_file_open(DIR_NAME "/synced.mta", RR_FILE_READ, &file) != RR_OK) {
		return UINT64_MAX;
	}

	rr_status_t st = rr_file_pread(&file, raw, sizeof(raw), 0, &n);

	rr_file_close(&file);

	for (size_t i = 0; st == RR_OK && i < RR_SYNCED_MARK_SLOTS; i++) {
		rr_synced_mark_t m;

		if (rr_synced_mark_decode(raw + i * RR_SYNCED_MARK_SLOT_BYTES, &m) == RR_OK &&
		    m.seq > best.seq) {
			best = m;
		}
	}

	return best.seq != 0 ? best.committed_index : UINT64_MAX;
}

static int wait_committed_on_disk(uint64_t want)
{
	for (int t = 0; t < 2000 && committed_on_disk() != want; t++) {
		pause_ms(1);
	}

	CHECK(committed_on_disk() == want);
	return 0;
}

/*
 * A noted commit is marked without a new write, capped at the synced index, never lowered, and
 * follows the interval like the synced index.
 */
static int test_mark_committed(void)
{
	static const uint64_t intervals[3] = {0, 1ull << 50, RR_FLUSHER_MARK_OFF};

	for (size_t i = 0; i < 3; i++) {
		clean();

		rr_txlog_t *log = open_log();
		tracker_t tr = {0};
		job_t j;
		rr_flusher_t *f = NULL;
		rr_flusher_config_t cfg = {0};

		CHECK(log != NULL);
		tr.log = log;
		cfg.log = log;
		cfg.mark_interval_ms = intervals[i];
		cfg.idle_poll_ms = 5;
		CHECK(rr_flusher_start(&cfg, &f) == RR_OK);
		CHECK(commit_one(f, &tr, &j, 1) == 0 && commit_one(f, &tr, &j, 2) == 0);

		if (intervals[i] == 0) {
			CHECK(wait_committed_on_disk(0) == 0);
			rr_flusher_note_committed(f, 1);
			CHECK(wait_committed_on_disk(1) == 0);
			rr_flusher_note_committed(f, 9);
			CHECK(wait_committed_on_disk(2) == 0);
			rr_flusher_note_committed(f, 1);
			pause_ms(50);
			CHECK(committed_on_disk() == 2);
		} else {
			/* A long interval waits for the stop; with the mark off nothing is written. */
			rr_flusher_note_committed(f, 2);
			pause_ms(50);
			CHECK(committed_on_disk() == (intervals[i] == RR_FLUSHER_MARK_OFF ? UINT64_MAX : 0));
		}

		rr_flusher_stop(f);
		CHECK(rr_txlog_marked_committed(log) == (intervals[i] == RR_FLUSHER_MARK_OFF ? 0u : 2u));
		rr_txlog_close(log);
	}

	return 0;
}

typedef struct gate {
	rr_txlog_t *log;
	atomic_int held;    /* the reply of entry 1 is running and waits */
	atomic_int release; /* let that reply return */
	uint64_t seen_mark; /* the mark at the reply of entry 2 */
	atomic_int done_count;
} gate_t;

static gate_t gate;

/* Entry 1's reply holds the flusher, so entry 2 queues behind it and no idle comes between. */
static void on_done_gated(rr_flush_req_t *req, rr_status_t st)
{
	if (st == RR_OK && req->index == 1) {
		atomic_store(&gate.held, 1);

		while (atomic_load(&gate.release) == 0) {
			pause_ms(1);
		}
	}

	if (st == RR_OK && req->index == 2) {
		gate.seen_mark = rr_txlog_marked_index(gate.log);
	}

	atomic_fetch_add(&gate.done_count, 1);
}

/* With interval 0 a batch is marked before the next batch, even when the queue never empties. */
static int test_mark_every_batch(void)
{
	clean();

	rr_txlog_t *log = open_log();
	tracker_t tr = {0};
	job_t jobs[2];
	rr_flusher_t *f = NULL;
	rr_flusher_config_t cfg = {0};

	CHECK(log != NULL);
	memset(&gate, 0, sizeof(gate));
	gate.log = log;
	gate.seen_mark = UINT64_MAX;
	tr.log = log;
	cfg.log = log;
	CHECK(rr_flusher_start(&cfg, &f) == RR_OK);

	for (int i = 0; i < 2; i++) {
		CHECK(job_init(&jobs[i], &tr, 1, (uint64_t) i + 1, 1) == 0);
		jobs[i].req.done = on_done_gated;
	}

	CHECK(rr_flusher_submit(f, &jobs[0].req) == RR_OK);

	while (atomic_load(&gate.held) == 0) {
		pause_ms(1);
	}

	CHECK(rr_flusher_submit(f, &jobs[1].req) == RR_OK);
	atomic_store(&gate.release, 1);

	while (atomic_load(&gate.done_count) < 2) {
		pause_ms(1);
	}

	rr_flusher_stop(f);
	CHECK(gate.seen_mark == 1);
	CHECK(rr_txlog_marked_index(log) == 2);
	rr_txlog_close(log);
	return 0;
}

#ifdef RR_TEST_HOOKS
#define FULL_FILE 1024u
#define FULL_WAIT_MS 5000

static rr_txlog_t *open_small_log(void)
{
	rr_txlog_config_t cfg = {0};
	rr_txlog_t *log = NULL;

	cfg.dir = DIR_NAME;
	cfg.group_id = GROUP;
	cfg.file_bytes = FULL_FILE;

	return rr_txlog_open(&cfg, &log) == RR_OK ? log : NULL;
}

/* Submit an append that expects index. finished stays false until done runs. */
static int submit_at(rr_flusher_t *f, tracker_t *tr, job_t *j, uint64_t index)
{
	CHECK(job_init(j, tr, 2, index, 1) == 0);
	j->result = RR_ERR_TIMEOUT;
	j->req.expected_index = index;
	CHECK(rr_flusher_submit(f, &j->req) == RR_OK);
	return 0;
}

static int wait_result(job_t *j)
{
	for (int i = 0; i < FULL_WAIT_MS && !atomic_load(&j->finished); i++) {
		pause_ms(1);
	}

	CHECK(atomic_load(&j->finished));
	return 0;
}

static int wait_full(const rr_flusher_t *f, bool full)
{
	for (int i = 0; i < FULL_WAIT_MS && rr_flusher_full(f) != full; i++) {
		pause_ms(1);
	}

	CHECK(rr_flusher_full(f) == full);
	return 0;
}

/* Commit entries until the next one needs a new file. */
static int fill_file(rr_flusher_t *f, tracker_t *tr, rr_txlog_t *log)
{
	job_t j;
	uint64_t before = rr_txlog_active_bytes(log);

	CHECK(submit_at(f, tr, &j, rr_flusher_synced_index(f) + 1) == 0);
	CHECK(wait_result(&j) == 0 && j.result == RR_OK);

	/* The entries have one size. A first entry of a new file follows its header. */
	uint64_t after = rr_txlog_active_bytes(log);
	uint64_t block = before >= RR_FILE_HEADER_BYTES && after > before
	                     ? after - before
	                     : after - RR_FILE_HEADER_BYTES;

	while (rr_txlog_active_bytes(log) + block <= FULL_FILE) {
		CHECK(submit_at(f, tr, &j, rr_flusher_synced_index(f) + 1) == 0);
		CHECK(wait_result(&j) == 0 && j.result == RR_OK);
	}

	return 0;
}

#define READS_IN_FLIGHT 64

typedef struct reader {
	rr_flusher_t *f;
	atomic_bool *stop;
	uint64_t index;
	rr_flush_req_t reqs[READS_IN_FLIGHT];
	uint8_t bufs[READS_IN_FLIGHT][PAYLOAD_MAX];
	atomic_bool busy[READS_IN_FLIGHT];
} reader_t;

static void read_done(rr_flush_req_t *req, rr_status_t st)
{
	RR_UNUSED(st);
	atomic_store((atomic_bool *) req->ctx, false);
}

/* Keep many reads queued, so the flusher seldom finds its queue empty. */
static void *reader_main(void *arg)
{
	reader_t *r = arg;

	while (!atomic_load(r->stop)) {
		for (int i = 0; i < READS_IN_FLIGHT; i++) {
			if (atomic_load(&r->busy[i])) {
				continue;
			}

			rr_flush_req_t *q = &r->reqs[i];

			memset(q, 0, sizeof(*q));
			q->op = RR_FLUSH_READ;
			q->at_index = r->index;
			q->read_buf = r->bufs[i];
			q->read_cap = PAYLOAD_MAX;
			q->done = read_done;
			q->ctx = &r->busy[i];
			atomic_store(&r->busy[i], true);

			if (rr_flusher_submit(r->f, q) != RR_OK) {
				atomic_store(&r->busy[i], false);
			}
		}
	}

	for (int i = 0; i < READS_IN_FLIGHT; i++) {
		while (atomic_load(&r->busy[i])) {
			pause_ms(1);
		}
	}

	return NULL;
}

static int test_disk_full(void)
{
	clean();

	rr_txlog_t *log = open_small_log();
	tracker_t tr = {0};
	rr_flusher_t *f = NULL;
	rr_flusher_config_t cfg = {0};
	job_t a;
	job_t b;
	job_t c;
	uint8_t buf[PAYLOAD_MAX];
	rr_flusher_entry_t fe;

	CHECK(log != NULL);
	tr.log = log;
	cfg.log = log;
	cfg.full_retry_ms = 60000;
	CHECK(rr_flusher_start(&cfg, &f) == RR_OK);
	CHECK(fill_file(f, &tr, log) == 0);

	uint64_t k = rr_flusher_synced_index(f);

	/* The roll finds the disk full: the first append waits, the next one is given back. */
	rr_storage_test_txlog_full(log, true);
	CHECK(submit_at(f, &tr, &a, k + 1) == 0 && submit_at(f, &tr, &b, k + 2) == 0);
	CHECK(wait_full(f, true) == 0 && wait_result(&b) == 0);
	CHECK(b.result == RR_ERR_NOSPACE && !atomic_load(&a.finished));
	CHECK(rr_flusher_synced_index(f) == k && !rr_flusher_failed(f));
	CHECK(rr_flusher_wait_synced(f, k + 1) == RR_ERR_NOSPACE);
	CHECK(rr_flusher_wait_synced(f, k) == RR_OK);

	/* Reads pass the waiting append. */
	CHECK(rr_flusher_read_sync(f, k, buf, sizeof(buf), &fe) == RR_OK && fe.term == 1);
	CHECK(rr_flusher_read_sync(f, k + 1, buf, sizeof(buf), &fe) == RR_ERR_NOT_FOUND);

	/* A cut above the waiting append keeps it. */
	CHECK(rr_flusher_truncate_sync(f, k + 2) == RR_OK);
	CHECK(!atomic_load(&a.finished) && rr_flusher_full(f));

	/* Space is back: a new append is given back while one waits; a compaction brings a try. */
	job_t cmp;

	rr_storage_test_txlog_full(log, false);
	CHECK(submit_at(f, &tr, &c, k + 2) == 0 && wait_result(&c) == 0);
	CHECK(c.result == RR_ERR_NOSPACE && !atomic_load(&a.finished));
	CHECK(job_init(&cmp, &tr, 1, 0, 1) == 0);
	cmp.req.op = RR_FLUSH_COMPACT;
	cmp.req.at_index = 1;
	CHECK(rr_flusher_submit(f, &cmp.req) == RR_OK);
	CHECK(wait_result(&a) == 0 && a.result == RR_OK && a.req.index == k + 1);
	CHECK(wait_full(f, false) == 0);

	/* One sent before the give-back reached its sender would leave a gap: it is given back too. */
	CHECK(submit_at(f, &tr, &c, k + 3) == 0 && wait_result(&c) == 0);
	CHECK(c.result == RR_ERR_NOSPACE);

	/* The lowest given-back one comes again: after it a gap is a misuse again. */
	CHECK(submit_at(f, &tr, &b, k + 2) == 0 && wait_result(&b) == 0);
	CHECK(b.result == RR_OK && b.req.index == k + 2);
	CHECK(submit_at(f, &tr, &c, k + 5) == 0 && wait_result(&c) == 0);
	CHECK(c.result == RR_ERR_INVALID);
	CHECK(submit_at(f, &tr, &c, k + 3) == 0 && wait_result(&c) == 0);
	CHECK(c.result == RR_OK && c.req.index == k + 3 && rr_flusher_synced_index(f) == k + 3);

	/* A cut at the waiting append drops it, and forgets what was given back. */
	CHECK(fill_file(f, &tr, log) == 0);
	k = rr_flusher_synced_index(f);
	rr_storage_test_txlog_full(log, true);
	CHECK(submit_at(f, &tr, &a, k + 1) == 0 && submit_at(f, &tr, &b, k + 2) == 0);
	CHECK(wait_full(f, true) == 0 && wait_result(&b) == 0 && b.result == RR_ERR_NOSPACE);
	CHECK(rr_flusher_truncate_sync(f, k + 1) == RR_OK);
	CHECK(a.result == RR_ERR_INVALID && !rr_flusher_full(f));
	CHECK(rr_flusher_synced_index(f) == k);
	rr_storage_test_txlog_full(log, false);
	CHECK(submit_at(f, &tr, &c, k + 3) == 0 && wait_result(&c) == 0);
	CHECK(c.result == RR_ERR_INVALID);

	/* A cut below it drops it too. */
	rr_storage_test_txlog_full(log, true);
	CHECK(submit_at(f, &tr, &a, k + 1) == 0 && wait_full(f, true) == 0);
	CHECK(rr_flusher_truncate_sync(f, k) == RR_OK);
	CHECK(a.result == RR_ERR_INVALID && !rr_flusher_full(f));
	CHECK(rr_flusher_synced_index(f) == k - 1);

	/* Stop answers what still waits. */
	rr_storage_test_txlog_full(log, false);
	CHECK(fill_file(f, &tr, log) == 0);
	k = rr_flusher_synced_index(f);
	rr_storage_test_txlog_full(log, true);
	CHECK(submit_at(f, &tr, &a, k + 1) == 0 && wait_full(f, true) == 0);
	rr_flusher_stop(f);
	CHECK(a.result == RR_ERR_NOSPACE);

	/* The retry interval alone brings the append through. */
	rr_storage_test_txlog_full(log, false);
	cfg.full_retry_ms = 20;
	CHECK(rr_flusher_start(&cfg, &f) == RR_OK);
	CHECK(fill_file(f, &tr, log) == 0);
	k = rr_flusher_synced_index(f);
	rr_storage_test_txlog_full(log, true);
	CHECK(submit_at(f, &tr, &a, k + 1) == 0 && wait_full(f, true) == 0);
	pause_ms(60);
	CHECK(!atomic_load(&a.finished));

	/* Readers keep the queue busy: the try still comes. */
	static reader_t rd[PRODUCERS];
	atomic_bool stop = false;
	rr_thread_t th[PRODUCERS];

	for (int i = 0; i < PRODUCERS; i++) {
		memset(&rd[i], 0, sizeof(rd[i]));
		rd[i].f = f;
		rd[i].stop = &stop;
		rd[i].index = k;
		CHECK(rr_thread_create(&th[i], reader_main, &rd[i]) == RR_OK);
	}

	rr_storage_test_txlog_full(log, false);

	int rc = wait_result(&a);

	atomic_store(&stop, true);

	for (int i = 0; i < PRODUCERS; i++) {
		CHECK(rr_thread_join(&th[i], NULL) == RR_OK);
	}

	CHECK(rc == 0 && a.result == RR_OK && a.req.index == k + 1);
	CHECK(wait_full(f, false) == 0);
	rr_flusher_stop(f);
	rr_txlog_close(log);
	return 0;
}
#endif

int main(void)
{
	int rc = test_basic() | test_concurrent() | test_invalid() | test_start_rejects() |
	         test_wake_without_poll() | test_truncate_and_read() | test_mark_interval() |
	         test_mark_every_batch() | test_mark_committed();

#ifdef RR_TEST_HOOKS
	rc |= test_disk_full();
#endif

	clean();

	if (rc == 0) {
		puts("flusher ok");
	}

	return rc;
}
