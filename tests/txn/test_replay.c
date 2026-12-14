/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/partition.h"
#include "ratchet/format/principal_hash.h"
#include "ratchet/format/txn_payload.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/metafile.h"
#include "ratchet/storage/segment.h"
#include "ratchet/storage/txlog.h"
#include "ratchet/txn/replay.h"

static uint8_t segment_buf[RR_SEGMENT_BUF_BYTES];

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "test_replay.d"
#define LOG_DIR ROOT "/log"
#define LOG2_DIR ROOT "/log2"
#define META_DIR ROOT "/meta"
#define META_FILE META_DIR "/meta.mta"
#define SEG0 ROOT "/seg-0.prt"
#define SEG1 ROOT "/seg-1.prt"
#define GROUP 3u
#define TOPIC 5u
#define PARTS 2u
#define ENTRIES 4u
#define PER_PART 3u /* messages of each partition in each entry */
#define PER_ENTRY (PER_PART * PARTS)
#define SNAP_MAX 65536u

static uint8_t payloads[ENTRIES + 1][4096];
static size_t payload_lens[ENTRIES + 1];
static rr_txn_msg_t msgs[PER_ENTRY];
static uint8_t values[PER_ENTRY];

static rr_segment_t *segs[PARTS];
static rr_txlog_t *log_main;

static rr_status_t rm_visit(const char *name, void *ctx)
{
	char path[256];

	snprintf(path, sizeof(path), "%s/%s", (const char *) ctx, name);
	rr_file_unlink(path);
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
	rm_dir(LOG_DIR);
	rm_dir(LOG2_DIR);
	rm_dir(META_DIR);
	rm_dir(ROOT);
}

static uint64_t entry_ts(uint32_t entry)
{
	return 1000u * entry;
}

static int build_payloads(void)
{
	uint8_t id = 0;

	for (uint32_t e = 1; e <= ENTRIES; e++) {
		uint32_t need[PARTS] = {PER_PART, PER_PART};
		uint32_t n = 0;

		while (n < PER_ENTRY) {
			uint8_t key[RR_IDEM_KEY_BYTES];

			id++;
			memset(key, id, sizeof(key));

			uint32_t p = rr_partition_for(key, PARTS);

			if (need[p] == 0) {
				continue;
			}

			need[p]--;
			values[n] = id;
			memset(&msgs[n], 0, sizeof(msgs[n]));
			msgs[n].topic_id = TOPIC;
			msgs[n].rec.payload_tag = 1;
			memcpy(msgs[n].rec.idem_key, key, sizeof(key));
			msgs[n].rec.value = &values[n];
			msgs[n].rec.value_len = 1;
			n++;
		}

		rr_txn_payload_t p = {1, e, entry_ts(e), msgs, n};

		CHECK(rr_txn_payload_encode(&p, payloads[e], sizeof(payloads[e]), &payload_lens[e]) ==
		      RR_OK);
	}

	return 0;
}

static int append_entry(rr_txlog_t *log, uint32_t e)
{
	rr_txlog_entry_t ent = {0};

	ent.term = 2;
	ent.kind = RR_TXLOG_COMMIT;
	ent.group_id = GROUP;
	ent.payload = payloads[e];
	ent.payload_len = (uint32_t) payload_lens[e];
	uint64_t first = 0;

	CHECK(rr_txlog_append(log, &ent, 1, &first) == RR_OK && first == e);
	CHECK(rr_txlog_sync(log) == RR_OK);
	return 0;
}

static int open_log(const char *dir, uint64_t file_bytes, rr_txlog_t **out)
{
	rr_txlog_config_t cfg = {0};

	cfg.dir = dir;
	cfg.group_id = GROUP;
	cfg.file_bytes = file_bytes;
	CHECK(rr_txlog_open(&cfg, out) == RR_OK);
	return 0;
}

static int open_segments(bool create)
{
	static const char *const paths[PARTS] = {SEG0, SEG1};

	for (uint32_t p = 0; p < PARTS; p++) {
		if (create) {
			rr_segment_config_t cfg = {0};

			cfg.path = paths[p];
			cfg.group_id = GROUP;
			cfg.segment_id = p;
			cfg.partition_map_version = 1;
			CHECK(rr_segment_create(&cfg, &segs[p]) == RR_OK);
		} else {
			CHECK(rr_segment_open(paths[p], 0, NULL, 0, &segs[p]) == RR_OK);
		}
	}

	return 0;
}

static void close_segments(void)
{
	for (uint32_t p = 0; p < PARTS; p++) {
		rr_segment_close(segs[p]);
		segs[p] = NULL;
	}
}

static rr_status_t run(rr_txlog_t *log, uint32_t topic_count, rr_replay_result_t *res)
{
	rr_replay_topic_t topic = {TOPIC, PARTS, segs};
	rr_replay_config_t cfg = {0};

	cfg.segment_buf = segment_buf;
	cfg.log = log;
	cfg.meta_dir = META_DIR;
	cfg.group_id = GROUP;
	cfg.topics = &topic;
	cfg.topic_count = topic_count;
	return rr_replay_run(&cfg, res);
}

typedef struct snap {
	uint8_t data[SNAP_MAX];
	size_t len;
} snap_t;

static snap_t snap_seg1;
static snap_t snap_meta;

static int take(const char *path, snap_t *s)
{
	rr_file_t f;

	CHECK(rr_file_open(path, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_pread(&f, s->data, sizeof(s->data), 0, &s->len) == RR_OK);
	CHECK(s->len > 0 && s->len < sizeof(s->data));
	rr_file_close(&f);
	return 0;
}

static int restore(const char *path, const snap_t *s)
{
	rr_file_t f;

	rr_file_unlink(path);
	CHECK(rr_file_open(path, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, s->data, s->len, 0) == RR_OK);
	rr_file_close(&f);
	return 0;
}

/* Every partition holds n entries, and the apply and the saved state agree. */
static int check_state(const rr_replay_result_t *res, uint32_t n)
{
	CHECK(rr_segment_next_offset(segs[0]) == (uint64_t) PER_PART * n);
	CHECK(rr_segment_next_offset(segs[1]) == (uint64_t) PER_PART * n);

	uint64_t seq = 0;

	CHECK(rr_apply_topic_next_seq(res->apply, TOPIC, &seq) == RR_OK);
	CHECK(seq == 1u + (uint64_t) PER_ENTRY * n);

	rr_meta_t m;

	CHECK(rr_meta_load(META_DIR, GROUP, &m) == RR_OK);
	CHECK(m.applied_index == n && m.last_commit_time == entry_ts(n));

	const rr_meta_topic_t *t = rr_meta_find_topic(&m, TOPIC);

	CHECK(t != NULL && t->next_seq == seq && t->partition_count == PARTS);
	CHECK(t->next_offsets[0] == (uint64_t) PER_PART * n &&
	      t->next_offsets[1] == t->next_offsets[0]);
	rr_meta_free(&m);
	CHECK(res->last_commit_ts_us == entry_ts(n) && res->term == 2);
	return 0;
}

static int test_normal_and_crash_points(void)
{
	rr_replay_result_t res;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK && rr_dir_create(META_DIR) == RR_OK);
	CHECK(open_log(LOG_DIR, 0, &log_main) == 0);

	for (uint32_t e = 1; e <= 3; e++) {
		CHECK(append_entry(log_main, e) == 0);
	}

	CHECK(open_segments(true) == 0);

	/* A new node replays the whole log. */
	CHECK(run(log_main, 1, &res) == RR_OK);
	CHECK(res.entries_applied == 3 && check_state(&res, 3) == 0);
	rr_replay_result_free(&res);

	/* A second start finds nothing to do and writes nothing twice. */
	CHECK(run(log_main, 1, &res) == RR_OK);
	CHECK(res.entries_applied == 0 && check_state(&res, 3) == 0);
	rr_replay_result_free(&res);

	/* Snapshot the state after entry 3, then apply entry 4. */
	CHECK(take(SEG1, &snap_seg1) == 0 && take(META_FILE, &snap_meta) == 0);
	CHECK(append_entry(log_main, 4) == 0);
	CHECK(run(log_main, 1, &res) == RR_OK);
	CHECK(res.entries_applied == 1 && check_state(&res, 4) == 0);
	rr_replay_result_free(&res);
	close_segments();

	/* Crash between partitions: partition 0 has entry 4, partition 1 and the checkpoint do not. */
	CHECK(restore(SEG1, &snap_seg1) == 0 && restore(META_FILE, &snap_meta) == 0);
	CHECK(open_segments(false) == 0);
	CHECK(rr_segment_next_offset(segs[0]) == (uint64_t) PER_PART * 4);
	CHECK(rr_segment_next_offset(segs[1]) == (uint64_t) PER_PART * 3);
	CHECK(run(log_main, 1, &res) == RR_OK);
	CHECK(res.entries_applied == 1 && check_state(&res, 4) == 0);
	rr_replay_result_free(&res);

	/* Crash after the segment sync and before the checkpoint: the segments are complete. */
	close_segments();
	CHECK(restore(META_FILE, &snap_meta) == 0);
	CHECK(open_segments(false) == 0);
	CHECK(run(log_main, 1, &res) == RR_OK);
	CHECK(res.entries_applied == 1 && check_state(&res, 4) == 0);
	rr_replay_result_free(&res);

	/* Crash after the checkpoint and before the log drop: nothing is left to apply. */
	CHECK(run(log_main, 1, &res) == RR_OK);
	CHECK(res.entries_applied == 0 && check_state(&res, 4) == 0);
	rr_replay_result_free(&res);
	return 0;
}

static int test_refuse_to_start(void)
{
	rr_replay_result_t res;
	snap_t good_meta;

	CHECK(take(META_FILE, &good_meta) == 0);

	/* A segment behind the checkpoint is lost data. */
	close_segments();
	CHECK(restore(SEG1, &snap_seg1) == 0);
	CHECK(open_segments(false) == 0);
	CHECK(run(log_main, 1, &res) == RR_ERR_CORRUPT);
	CHECK(res.apply == NULL);

	/* A checkpoint topic that the caller does not list. */
	CHECK(run(log_main, 0, &res) == RR_ERR_CORRUPT);

	/* A log that ends before the applied index. */
	rr_txlog_t *empty;

	CHECK(open_log(LOG2_DIR, 0, &empty) == 0);
	CHECK(run(empty, 1, &res) == RR_ERR_CORRUPT);
	rr_txlog_close(empty);

	/* A log that no longer holds the entries after the applied index. */
	rr_txlog_t *small;

	CHECK(open_log(LOG2_DIR, 1, &small) == 0);

	for (uint32_t e = 1; e <= 3; e++) {
		CHECK(append_entry(small, e) == 0);
	}

	CHECK(rr_txlog_drop_before(small, 3) == RR_OK);
	CHECK(rr_txlog_first_index(small) == 3);
	CHECK(restore(META_FILE, &snap_meta) == 0);

	rr_meta_t old;

	CHECK(rr_meta_load(META_DIR, GROUP, &old) == RR_OK);
	old.applied_index = 1;
	CHECK(rr_meta_save(META_DIR, &old) == RR_OK);
	rr_meta_free(&old);
	CHECK(run(small, 1, &res) == RR_ERR_CORRUPT);
	rr_txlog_close(small);

	/* A damaged metadata file. */
	good_meta.data[good_meta.len / 2] ^= 0x40u;
	CHECK(restore(META_FILE, &good_meta) == 0);
	CHECK(run(log_main, 1, &res) == RR_ERR_CORRUPT);
	return 0;
}

/* A PREPARE entry with the messages of entry 1 of the table above, then its decision. */
static int append_raw(rr_txlog_t *log, uint8_t kind, const uint8_t *payload, size_t len,
                      uint64_t want_index)
{
	rr_txlog_entry_t ent = {0};
	uint64_t first = 0;

	ent.term = 2;
	ent.kind = kind;
	ent.group_id = GROUP;
	ent.payload = payload;
	ent.payload_len = (uint32_t) len;
	CHECK(rr_txlog_append(log, &ent, 1, &first) == RR_OK && first == want_index);
	CHECK(rr_txlog_sync(log) == RR_OK);
	return 0;
}

/* A log that a snapshot started: empty, first index 5, with the checkpoint at applied index 4. */
static int test_log_from_snapshot(void)
{
	rr_replay_result_t res;
	rr_txlog_t *log = NULL;
	rr_txlog_config_t cfg = {0};

	cfg.dir = LOG2_DIR;
	cfg.group_id = GROUP;
	cfg.file_bytes = 0;

	CHECK(rr_txlog_install(&cfg, 4, 2) == RR_OK && open_log(LOG2_DIR, 0, &log) == 0);
	CHECK(rr_txlog_first_index(log) == 5 && rr_txlog_last_index(log) == 4);
	CHECK(run(log, 1, &res) == RR_OK);
	CHECK(res.entries_applied == 0 && check_state(&res, 4) == 0);
	rr_replay_result_free(&res);
	rr_txlog_close(log);
	rm_dir(LOG2_DIR);

	/* A log that ends below the applied index, and one that starts after the next entry. */
	CHECK(rr_txlog_install(&cfg, 3, 2) == RR_OK && open_log(LOG2_DIR, 0, &log) == 0);
	CHECK(run(log, 1, &res) == RR_ERR_CORRUPT);
	rr_txlog_close(log);
	rm_dir(LOG2_DIR);
	CHECK(rr_txlog_install(&cfg, 6, 2) == RR_OK && open_log(LOG2_DIR, 0, &log) == 0);
	CHECK(append_raw(log, RR_TXLOG_COMMIT, payloads[1], payload_lens[1], 7) == 0);
	CHECK(run(log, 1, &res) == RR_ERR_CORRUPT);
	rr_txlog_close(log);
	rm_dir(LOG2_DIR);
	return 0;
}

static int test_prepared_across_restart(void)
{
	static uint8_t prep[4096];
	uint8_t dec[RR_TXN_DECISION_BYTES];
	uint8_t who[RR_PRINCIPAL_HASH_BYTES];
	rr_replay_result_t res;
	rr_meta_t m;
	rr_prepared_info_t info;
	uint32_t count = rr_get_le32(payloads[1] + 4);
	size_t head;

	CHECK(rr_principal_hash((const uint8_t *) "spiffe://org/app", 16, who) == RR_OK);
	head = rr_txn_prepare_head_encode(prep, count, 1, 1, entry_ts(1), who);
	CHECK(head > 0);
	memcpy(prep + head, payloads[1] + RR_TXN_PAYLOAD_FIXED_BYTES,
	       payload_lens[1] - RR_TXN_PAYLOAD_FIXED_BYTES);

	close_segments();
	rr_txlog_close(log_main);
	log_main = NULL;
	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK && rr_dir_create(META_DIR) == RR_OK);
	CHECK(open_log(LOG_DIR, 0, &log_main) == 0);
	CHECK(open_segments(true) == 0);
	CHECK(append_raw(log_main, RR_TXLOG_PREPARE, prep,
	                 head + payload_lens[1] - RR_TXN_PAYLOAD_FIXED_BYTES, 1) == 0);

	/* The checkpoint holds the prepared row and the segments are empty. */
	CHECK(run(log_main, 1, &res) == RR_OK && res.entries_applied == 1);
	CHECK(rr_apply_prepared_count(res.apply) == 1);
	CHECK(rr_segment_next_offset(segs[0]) == 0 && rr_segment_next_offset(segs[1]) == 0);
	rr_replay_result_free(&res);
	CHECK(rr_meta_load(META_DIR, GROUP, &m) == RR_OK);
	CHECK(m.applied_index == 1 && m.prepared_count == 1 && m.prepared[0].index == 1);
	CHECK(memcmp(m.prepared[0].owner, who, sizeof(who)) == 0 && m.decided_count == 0);
	rr_meta_free(&m);

	/* After a restart the decision reads the PREPARE entry from the log and writes the messages. */
	rr_txn_decision_encode(dec, 1, 1, entry_ts(9), 1);
	CHECK(append_raw(log_main, RR_TXLOG_COMMIT, dec, sizeof(dec), 2) == 0);
	CHECK(run(log_main, 1, &res) == RR_OK && res.entries_applied == 1);
	CHECK(rr_apply_prepared_count(res.apply) == 0);
	CHECK(rr_apply_prepared_find(res.apply, 1, &info) == RR_ERR_NOT_FOUND);
	CHECK(rr_segment_next_offset(segs[0]) == PER_PART &&
	      rr_segment_next_offset(segs[1]) == PER_PART);
	CHECK(res.last_commit_ts_us == entry_ts(9));
	rr_replay_result_free(&res);
	CHECK(rr_meta_load(META_DIR, GROUP, &m) == RR_OK);
	CHECK(m.applied_index == 2 && m.prepared_count == 0 && m.decided_count == 1);
	CHECK(m.decided[0].index == 1 && m.decided[0].outcome == 1);
	rr_meta_free(&m);

	/* A start from no checkpoint replays both entries to the same result. */
	CHECK(rr_file_unlink(META_FILE) == RR_OK);
	close_segments();
	CHECK(rr_file_unlink(SEG0) == RR_OK && rr_file_unlink(SEG1) == RR_OK);
	CHECK(open_segments(true) == 0);
	CHECK(run(log_main, 1, &res) == RR_OK && res.entries_applied == 2);
	CHECK(rr_apply_prepared_count(res.apply) == 0);
	CHECK(rr_segment_next_offset(segs[0]) == PER_PART &&
	      rr_segment_next_offset(segs[1]) == PER_PART);
	rr_replay_result_free(&res);

	close_segments();
	rr_txlog_close(log_main);
	log_main = NULL;
	return 0;
}

int main(void)
{
	if (build_payloads() != 0 || test_normal_and_crash_points() != 0 ||
	    test_log_from_snapshot() != 0 || test_refuse_to_start() != 0 ||
	    test_prepared_across_restart() != 0) {
		close_segments();
		rr_txlog_close(log_main);
		clean();
		return 1;
	}

	close_segments();
	rr_txlog_close(log_main);
	clean();

	rr_mem_stats_t s;

	rr_mem_get_total_stats(&s);

	if (s.used_bytes != 0) {
		fprintf(stderr, "FAIL leak %llu bytes\n", (unsigned long long) s.used_bytes);
		return 1;
	}

	puts("replay: ok");
	return 0;
}
