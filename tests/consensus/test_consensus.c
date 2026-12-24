/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/consensus/consensus.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/txlog_entry.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define MAX_ENTRIES 256
#define PAYLOAD_BYTES 1024u

typedef struct stored {
	uint64_t index;
	uint64_t term;
	uint8_t kind;
	uint8_t first_byte;
	uint32_t len;
} stored_t;

/* A writer that is durable only when the test calls fake_sync, like a flusher between batches. */
typedef struct fake {
	stored_t written[MAX_ENTRIES];
	size_t written_n;
	uint64_t synced;
	size_t sync_calls;
	stored_t applied[MAX_ENTRIES];
	size_t applied_n;
	uint64_t persisted_term;
	int32_t persisted_vote;
	size_t persist_calls;
	uint64_t clock_us;
	int fail_write;
	int full; /* the writer refuses with RR_ERR_NOSPACE, as on a full disk */
	size_t write_calls;
} fake_t;

static rr_status_t fake_write(void *ctx, const rr_consensus_entry_t *e)
{
	fake_t *f = ctx;

	f->write_calls++;

	if (f->full) {
		return RR_ERR_NOSPACE;
	}

	if (f->fail_write || f->written_n == MAX_ENTRIES) {
		return RR_ERR_IO;
	}

	stored_t *s = &f->written[f->written_n++];

	s->index = e->index;
	s->term = e->term;
	s->kind = e->kind;
	s->first_byte = e->payload_len > 0 ? e->payload[0] : 0;
	s->len = e->payload_len;

	return RR_OK;
}

static void fake_sync(fake_t *f)
{
	f->synced = f->written_n > 0 ? f->written[f->written_n - 1].index : f->synced;
	f->sync_calls++;
}

static rr_status_t fake_wait_synced(void *ctx, uint64_t index)
{
	fake_t *f = ctx;

	if (f->synced < index) {
		fake_sync(f);
	}

	return f->synced >= index ? RR_OK : RR_ERR_IO;
}

static uint64_t fake_synced_index(void *ctx)
{
	fake_t *f = ctx;

	return f->synced;
}

static rr_status_t fake_apply(void *ctx, const rr_consensus_entry_t *e, bool may_keep, bool *kept)
{
	fake_t *f = ctx;

	RR_UNUSED(may_keep);
	*kept = false;

	if (f->applied_n == MAX_ENTRIES) {
		return RR_ERR_IO;
	}

	stored_t *s = &f->applied[f->applied_n++];

	s->index = e->index;
	s->term = e->term;
	s->kind = e->kind;
	s->first_byte = e->payload_len > 0 ? e->payload[0] : 0;
	s->len = e->payload_len;

	return RR_OK;
}

static rr_status_t fake_persist(void *ctx, uint64_t term, int32_t vote)
{
	fake_t *f = ctx;

	f->persisted_term = term;
	f->persisted_vote = vote;
	f->persist_calls++;

	return RR_OK;
}

static uint64_t fake_clock(void *ctx)
{
	fake_t *f = ctx;

	f->clock_us += 10000;

	return f->clock_us;
}

static void fake_config(fake_t *f, rr_consensus_config_t *cfg)
{
	memset(f, 0, sizeof(*f));
	memset(cfg, 0, sizeof(*cfg));
	f->persisted_vote = -1;
	cfg->node_id = 1;
	cfg->vote = -1;
	cfg->ops.write = fake_write;
	cfg->ops.wait_synced = fake_wait_synced;
	cfg->ops.synced_index = fake_synced_index;
	cfg->ops.apply = fake_apply;
	cfg->ops.persist = fake_persist;
	cfg->ops.monotonic_us = fake_clock;
	cfg->ops.ctx = f;
}

static rr_status_t fill_byte(void *ctx, uint8_t *out, size_t len)
{
	memset(out, *(const uint8_t *) ctx, len);

	return RR_OK;
}

static rr_status_t fill_fail(void *ctx, uint8_t *out, size_t len)
{
	RR_UNUSED(ctx);
	RR_UNUSED(out);
	RR_UNUSED(len);

	return RR_ERR_INVALID;
}

static int mem_clean(void)
{
	rr_mem_stats_t s;

	rr_mem_get_stats(RR_MEM_CONSENSUS, &s);
	CHECK(s.used_bytes == 0);
	CHECK(s.alloc_calls == s.free_calls);

	return 0;
}

static int test_create_rules(void)
{
	fake_t f;
	rr_consensus_config_t cfg;
	rr_consensus_t *c = NULL;

	fake_config(&f, &cfg);
	CHECK(rr_consensus_create(&cfg, &c) == RR_ERR_INVALID);
	CHECK(c == NULL);

	rr_consensus_init();
	CHECK(rr_consensus_create(&cfg, &c) == RR_OK && c != NULL);
	rr_consensus_destroy(c);
	rr_consensus_destroy(NULL);

	cfg.node_id = -1;
	CHECK(rr_consensus_create(&cfg, &c) == RR_ERR_INVALID);
	fake_config(&f, &cfg);
	cfg.ops.write = NULL;
	CHECK(rr_consensus_create(&cfg, &c) == RR_ERR_INVALID);
	fake_config(&f, &cfg);
	cfg.applied_term = 3;
	CHECK(rr_consensus_create(&cfg, &c) == RR_ERR_INVALID);

	return mem_clean();
}

static int test_single_voter(void)
{
	fake_t f;
	rr_consensus_config_t cfg;
	rr_consensus_t *c = NULL;
	uint64_t index = 0;
	uint8_t b = 0x5A;

	fake_config(&f, &cfg);
	CHECK(rr_consensus_create(&cfg, &c) == RR_OK);
	CHECK(rr_consensus_start(c) == RR_OK);
	CHECK(!rr_consensus_is_leader(c));
	CHECK(rr_consensus_propose(c, RR_TXLOG_COMMIT, 16, fill_byte, &b, &index) == RR_ERR_DENIED);

	CHECK(rr_consensus_tick(c) == RR_OK);
	CHECK(rr_consensus_is_leader(c) && rr_consensus_term(c) == 1);
	CHECK(f.persisted_term == 1 && f.persist_calls >= 1);
	CHECK(f.written_n == 1 && f.written[0].kind == RR_TXLOG_NOOP && f.written[0].index == 1);
	CHECK(f.written[0].term == 1 && f.synced == 1);
	CHECK(f.applied_n == 1 && f.applied[0].kind == RR_TXLOG_NOOP);
	CHECK(rr_consensus_commit_index(c) == 1 && rr_consensus_applied_index(c) == 1);

	CHECK(rr_consensus_propose(c, RR_TXLOG_NOOP, 0, fill_byte, &b, &index) == RR_ERR_INVALID);
	CHECK(rr_consensus_propose(c, RR_TXLOG_COMMIT, 16, fill_fail, &b, &index) == RR_ERR_INVALID);
	CHECK(rr_consensus_propose(c, RR_TXLOG_COMMIT, 16, fill_byte, &b, &index) == RR_OK);
	CHECK(index == 2 && f.written_n == 2 && f.written[1].first_byte == 0x5A);

	CHECK(rr_consensus_tick(c) == RR_OK);
	CHECK(f.applied_n == 1 && rr_consensus_applied_index(c) == 1);

	fake_sync(&f);
	CHECK(rr_consensus_tick(c) == RR_OK);
	CHECK(f.applied_n == 2 && f.applied[1].index == 2 && f.applied[1].kind == RR_TXLOG_COMMIT);
	CHECK(f.applied[1].len == 16 && f.applied[1].first_byte == 0x5A && f.applied[1].term == 1);

	rr_consensus_destroy(c);
	return mem_clean();
}

static int test_group_commit(void)
{
	fake_t f;
	rr_consensus_config_t cfg;
	rr_consensus_t *c = NULL;
	uint64_t index = 0;
	uint8_t b = 7;
	rr_mem_stats_t before;
	rr_mem_stats_t peak;
	rr_mem_stats_t after;

	fake_config(&f, &cfg);
	CHECK(rr_consensus_create(&cfg, &c) == RR_OK && rr_consensus_start(c) == RR_OK);
	CHECK(rr_consensus_tick(c) == RR_OK);
	rr_mem_get_stats(RR_MEM_CONSENSUS, &before);

	size_t syncs = f.sync_calls;

	for (uint64_t i = 0; i < 100; i++) {
		b = (uint8_t) (i + 1);
		CHECK(rr_consensus_propose(c, RR_TXLOG_COMMIT, PAYLOAD_BYTES, fill_byte, &b, &index) ==
		      RR_OK);
		CHECK(index == i + 2);
	}

	rr_mem_get_stats(RR_MEM_CONSENSUS, &peak);
	CHECK(peak.used_bytes > before.used_bytes + 100u * PAYLOAD_BYTES);
	fake_sync(&f);
	CHECK(f.sync_calls == syncs + 1);

	do {
		CHECK(rr_consensus_tick(c) == RR_OK);
	} while (rr_consensus_pending(c));

	CHECK(f.applied_n == 101 && rr_consensus_applied_index(c) == 101);

	for (size_t i = 1; i < 101; i++) {
		CHECK(f.applied[i].index == i + 1 && f.applied[i].first_byte == (uint8_t) i);
	}

	rr_mem_get_stats(RR_MEM_CONSENSUS, &after);
	CHECK(after.used_bytes < before.used_bytes + 4u * PAYLOAD_BYTES);
	CHECK(f.sync_calls == syncs + 1);

	rr_consensus_destroy(c);
	return mem_clean();
}

static int test_restart(void)
{
	fake_t f;
	rr_consensus_config_t cfg;
	rr_consensus_t *c = NULL;
	uint8_t data[8] = {9, 9, 9, 9, 9, 9, 9, 9};
	rr_consensus_entry_t e = {0};

	fake_config(&f, &cfg);
	cfg.applied_index = 2;
	cfg.applied_term = 1;
	cfg.term = 1;
	CHECK(rr_consensus_create(&cfg, &c) == RR_OK);

	e.index = 4;
	e.term = 1;
	e.kind = RR_TXLOG_COMMIT;
	e.payload = data;
	e.payload_len = sizeof(data);
	CHECK(rr_consensus_load(c, &e) == RR_ERR_INVALID);

	e.index = 3;
	CHECK(rr_consensus_load(c, &e) == RR_OK);
	e.index = 4;
	CHECK(rr_consensus_load(c, &e) == RR_OK);
	e.index = 5;
	e.kind = 77;
	CHECK(rr_consensus_load(c, &e) == RR_ERR_INVALID);
	CHECK(rr_consensus_start(c) == RR_OK);

	f.synced = 4;
	CHECK(rr_consensus_tick(c) == RR_OK);
	CHECK(rr_consensus_is_leader(c) && rr_consensus_term(c) == 2 && f.persisted_term == 2);
	CHECK(f.written_n == 1 && f.written[0].index == 5 && f.written[0].term == 2);
	CHECK(f.written[0].kind == RR_TXLOG_NOOP);
	CHECK(f.applied_n == 3 && f.applied[0].index == 3 && f.applied[1].index == 4);
	CHECK(f.applied[0].len == sizeof(data) && f.applied[0].first_byte == 9);
	CHECK(f.applied[2].index == 5 && rr_consensus_applied_index(c) == 5);

	rr_consensus_destroy(c);
	return mem_clean();
}

static int test_write_failure(void)
{
	fake_t f;
	rr_consensus_config_t cfg;
	rr_consensus_t *c = NULL;
	uint64_t index = 0;
	uint8_t b = 1;

	fake_config(&f, &cfg);
	CHECK(rr_consensus_create(&cfg, &c) == RR_OK && rr_consensus_start(c) == RR_OK);
	CHECK(rr_consensus_tick(c) == RR_OK);

	f.fail_write = 1;
	CHECK(rr_consensus_propose(c, RR_TXLOG_COMMIT, 8, fill_byte, &b, &index) == RR_ERR_IO);
	CHECK(rr_consensus_tick(c) == RR_ERR_IO);
	CHECK(rr_consensus_propose(c, RR_TXLOG_COMMIT, 8, fill_byte, &b, &index) == RR_ERR_IO);

	rr_consensus_destroy(c);
	return mem_clean();
}

/* A writer that refuses for a full disk: the entries wait in the window and go to it in order. */
static int test_write_full(void)
{
	fake_t f;
	rr_consensus_config_t cfg;
	rr_consensus_t *c = NULL;
	uint64_t index = 0;
	uint8_t b = 0x21;

	fake_config(&f, &cfg);
	CHECK(rr_consensus_create(&cfg, &c) == RR_OK && rr_consensus_start(c) == RR_OK);
	CHECK(rr_consensus_tick(c) == RR_OK && f.written_n == 1 && f.synced == 1);

	f.full = 1;

	size_t calls = f.write_calls;

	CHECK(rr_consensus_propose(c, RR_TXLOG_COMMIT, 8, fill_byte, &b, &index) == RR_OK);
	CHECK(index == 2);
	b = 0x22;
	CHECK(rr_consensus_propose(c, RR_TXLOG_COMMIT, 8, fill_byte, &b, &index) == RR_OK);
	CHECK(index == 3 && f.written_n == 1 && f.write_calls == calls + 1);
	CHECK(rr_consensus_writes_wait(c));

	/* Each tick offers the first entry again, and only that one. */
	CHECK(rr_consensus_tick(c) == RR_OK && f.write_calls == calls + 2 && f.written_n == 1);
	CHECK(rr_consensus_applied_index(c) == 1);

	f.full = 0;
	CHECK(rr_consensus_writes_wait(c));
	CHECK(rr_consensus_tick(c) == RR_OK && f.written_n == 3 && !rr_consensus_writes_wait(c));
	CHECK(f.written[1].index == 2 && f.written[1].first_byte == 0x21);
	CHECK(f.written[2].index == 3 && f.written[2].first_byte == 0x22);
	fake_sync(&f);
	CHECK(rr_consensus_tick(c) == RR_OK && rr_consensus_applied_index(c) == 3);

	/* A new entry goes straight to the writer again. */
	CHECK(rr_consensus_propose(c, RR_TXLOG_COMMIT, 8, fill_byte, &b, &index) == RR_OK);
	CHECK(index == 4 && f.written_n == 4 && f.written[3].index == 4);

	rr_consensus_destroy(c);
	return mem_clean();
}

/* The writer gave back entries it took: they go to it again from the next tick, in order. */
static int test_rewrite_from(void)
{
	fake_t f;
	rr_consensus_config_t cfg;
	rr_consensus_t *c = NULL;
	uint64_t index = 0;
	uint8_t b = 0x31;

	fake_config(&f, &cfg);
	CHECK(rr_consensus_create(&cfg, &c) == RR_OK && rr_consensus_start(c) == RR_OK);
	CHECK(rr_consensus_tick(c) == RR_OK && f.written_n == 1);

	uint64_t term = rr_consensus_term(c);

	for (int i = 0; i < 3; i++, b++) {
		CHECK(rr_consensus_propose(c, RR_TXLOG_COMMIT, 8, fill_byte, &b, &index) == RR_OK);
	}

	CHECK(index == 4 && f.written_n == 4);

	/* The writer gave back 3 and 4. Nothing is offered before the next tick. */
	f.written_n = 2;
	CHECK(rr_consensus_rewrite_from(c, 3, term) && f.written_n == 2);
	CHECK(rr_consensus_tick(c) == RR_OK && f.written_n == 4);
	CHECK(f.written[2].index == 3 && f.written[2].first_byte == 0x32);
	CHECK(f.written[3].index == 4 && f.written[3].first_byte == 0x33);

	/* Another term or an index this node does not hold: a truncate replaced it. */
	size_t calls = f.write_calls;

	CHECK(!rr_consensus_rewrite_from(c, 4, term + 1) && !rr_consensus_rewrite_from(c, 5, term));
	CHECK(rr_consensus_tick(c) == RR_OK && f.write_calls == calls);

	/* Entry 5 waits for disk space and 4 was given back: the writer gets 4 first. */
	f.full = 1;
	CHECK(rr_consensus_propose(c, RR_TXLOG_COMMIT, 8, fill_byte, &b, &index) == RR_OK);
	CHECK(index == 5);
	f.written_n = 3;
	CHECK(rr_consensus_rewrite_from(c, 4, term) && rr_consensus_rewrite_from(c, 5, term));
	f.full = 0;
	CHECK(rr_consensus_tick(c) == RR_OK && f.written_n == 5);
	CHECK(f.written[3].index == 4 && f.written[4].index == 5 && f.written[4].first_byte == 0x34);
	fake_sync(&f);
	CHECK(rr_consensus_tick(c) == RR_OK && rr_consensus_applied_index(c) == 5);
	rr_consensus_destroy(c);

	/* The library grows its buffers by realloc, which counts as an allocation. */
	rr_mem_stats_t s;

	rr_mem_get_stats(RR_MEM_CONSENSUS, &s);
	CHECK(s.used_bytes == 0);
	return 0;
}

static rr_status_t fake_send(void *ctx, int32_t to, const rr_consensus_msg_t *msg)
{
	RR_UNUSED(ctx);
	RR_UNUSED(to);
	RR_UNUSED(msg);
	return RR_OK;
}

static rr_status_t fake_truncate(void *ctx, uint64_t from_index)
{
	RR_UNUSED(ctx);
	RR_UNUSED(from_index);
	return RR_OK;
}

static rr_status_t fake_read(void *ctx, uint64_t first, uint32_t max_entries, uint32_t max_bytes,
                             rr_consensus_read_fn visit, void *visit_ctx)
{
	RR_UNUSED(ctx);
	RR_UNUSED(first);
	RR_UNUSED(max_entries);
	RR_UNUSED(max_bytes);
	RR_UNUSED(visit);
	RR_UNUSED(visit_ctx);
	return RR_ERR_NOT_FOUND;
}

static rr_status_t append_from(rr_consensus_t *c, uint64_t term, uint64_t prev_idx,
                               uint64_t prev_term, const uint8_t *bytes, uint32_t n)
{
	rr_consensus_entry_t e[4];
	rr_consensus_msg_t m;

	memset(e, 0, sizeof(e));
	memset(&m, 0, sizeof(m));

	for (uint32_t i = 0; i < n; i++) {
		e[i].term = term;
		e[i].kind = RR_TXLOG_COMMIT;
		e[i].payload = &bytes[i];
		e[i].payload_len = 1;
	}

	m.type = RR_CONSENSUS_APPEND_REQ;
	m.term = term;
	m.leader_id = 2;
	m.msg_id = term * 100u + prev_idx;
	m.prev_log_idx = prev_idx;
	m.prev_log_term = prev_term;
	m.entries = e;
	m.entry_count = n;

	return rr_consensus_recv(c, 2, &m);
}

static rr_status_t fake_snap_store(void *ctx, uint64_t snapshot_index, uint64_t offset,
                                   const uint8_t *data, size_t len, bool last)
{
	RR_UNUSED(ctx);
	RR_UNUSED(snapshot_index);
	RR_UNUSED(offset);
	RR_UNUSED(data);
	RR_UNUSED(len);
	RR_UNUSED(last);
	return RR_OK;
}

static void fake_snap_clear(void *ctx)
{
	RR_UNUSED(ctx);
}

/* The state at index: the writer's log ends there, and the group is nodes 1 and 2. */
static rr_status_t fake_snap_load(void *ctx, uint64_t index, uint64_t term,
                                  rr_consensus_member_t *members, size_t max, size_t *count)
{
	fake_t *f = ctx;

	RR_UNUSED(term);

	if (max < 2) {
		return RR_ERR_INVALID;
	}

	memset(members, 0, 2 * sizeof(*members));
	members[0].id = 1;
	members[0].voting = 1;
	members[1].id = 2;
	members[1].voting = 1;
	*count = 2;
	f->written_n = 0;
	f->synced = index;
	return RR_OK;
}

/* A new leader's tail replaces entries the writer did not take: the new ones go to it in order. */
static int test_write_full_cut(void)
{
	static const uint8_t old_bytes[4] = {1, 2, 3, 4};
	static const uint8_t new_bytes[2] = {22, 23};
	int32_t peers[1] = {2};
	fake_t f;
	rr_consensus_config_t cfg;
	rr_consensus_t *c = NULL;

	fake_config(&f, &cfg);
	cfg.ops.send = fake_send;
	cfg.ops.truncate = fake_truncate;
	cfg.ops.read = fake_read;
	cfg.ops.snapshot_store = fake_snap_store;
	cfg.ops.snapshot_clear = fake_snap_clear;
	cfg.ops.snapshot_load = fake_snap_load;
	cfg.peers = peers;
	cfg.peer_count = 1;
	CHECK(rr_consensus_create(&cfg, &c) == RR_OK && rr_consensus_start(c) == RR_OK);

	CHECK(append_from(c, 1, 0, 0, old_bytes, 2) == RR_OK && f.written_n == 2);
	f.full = 1;
	CHECK(append_from(c, 1, 2, 1, old_bytes + 2, 2) == RR_OK && f.written_n == 2);

	/* The writer has 1 and 2. Index 3 waits. The new leader cuts from 2. */
	CHECK(append_from(c, 2, 1, 1, new_bytes, 2) == RR_OK && f.written_n == 2);
	f.full = 0;
	CHECK(rr_consensus_tick(c) == RR_OK && f.written_n == 4);
	CHECK(f.written[2].index == 2 && f.written[2].term == 2 && f.written[2].first_byte == 22);
	CHECK(f.written[3].index == 3 && f.written[3].term == 2 && f.written[3].first_byte == 23);

	/* Index 4 waits; a snapshot at 10 replaces it, and the writer next gets index 11. */
	static const uint8_t one = 0;
	rr_consensus_msg_t snap;

	f.full = 1;
	CHECK(append_from(c, 2, 3, 2, new_bytes, 1) == RR_OK && f.written_n == 4);
	memset(&snap, 0, sizeof(snap));
	snap.type = RR_CONSENSUS_SNAPSHOT_REQ;
	snap.term = 2;
	snap.leader_id = 2;
	snap.msg_id = 900;
	snap.snapshot_index = 10;
	snap.snapshot_term = 2;
	snap.chunk = &one;
	snap.chunk_len = 1;
	snap.last_chunk = 1;
	CHECK(rr_consensus_recv(c, 2, &snap) == RR_OK && f.written_n == 0);
	f.full = 0;
	CHECK(rr_consensus_tick(c) == RR_OK && f.written_n == 0);
	CHECK(append_from(c, 2, 10, 2, new_bytes, 1) == RR_OK && f.written_n == 1);
	CHECK(f.written[0].index == 11 && f.written[0].first_byte == 22);
	rr_consensus_destroy(c);

	/* The message buffers grow by realloc, which counts as an allocation: only the bytes balance.
	 */
	rr_mem_stats_t s;

	rr_mem_get_stats(RR_MEM_CONSENSUS, &s);
	CHECK(s.used_bytes == 0);
	return 0;
}

/* The bytes that a new group with this many peers holds, or 0 on a failure. */
static uint64_t group_bytes(size_t peers)
{
	int32_t ids[RR_CONSENSUS_PEERS_MAX];
	fake_t f;
	rr_consensus_config_t cfg;
	rr_consensus_t *c = NULL;
	rr_mem_stats_t s;

	for (size_t i = 0; i < peers; i++) {
		ids[i] = (int32_t) i + 100;
	}

	fake_config(&f, &cfg);
	cfg.ops.send = fake_send;
	cfg.ops.truncate = fake_truncate;
	cfg.ops.read = fake_read;
	cfg.peers = ids;
	cfg.peer_count = peers;

	if (rr_consensus_create(&cfg, &c) != RR_OK) {
		return 0;
	}

	rr_mem_get_stats(RR_MEM_CONSENSUS, &s);
	rr_consensus_destroy(c);
	return s.used_bytes;
}

/* A group pays for the peers it has: 8 bytes for each message that a peer may leave unanswered. */
/* The election timer that a node draws from seed. 0 when the group cannot be made. */
static uint64_t timer_of(int32_t node_id, uint64_t seed)
{
	fake_t f;
	rr_consensus_config_t cfg;
	rr_consensus_t *c = NULL;

	fake_config(&f, &cfg);
	cfg.node_id = node_id;
	cfg.random_seed = seed;
	cfg.election_timeout_ms = 1000;

	if (rr_consensus_create(&cfg, &c) != RR_OK) {
		return 0;
	}

	uint64_t ms = rr_consensus_election_timer_ms(c);

	rr_consensus_destroy(c);
	return ms;
}

/* Nodes that start together must not time out together, or every vote splits. */
static int test_election_timer(void)
{
	uint64_t by_node[3];
	uint64_t by_seed[3];

	for (int i = 0; i < 3; i++) {
		by_node[i] = timer_of(i + 1, 42);
		by_seed[i] = timer_of(1, (uint64_t) i + 7u);
		CHECK(by_node[i] >= 1000 && by_node[i] < 2000);
		CHECK(by_seed[i] >= 1000 && by_seed[i] < 2000);
	}

	/* One seed on every node still gives each node its own timer. */
	CHECK(by_node[0] != by_node[1] && by_node[0] != by_node[2] && by_node[1] != by_node[2]);
	CHECK(by_seed[0] != by_seed[1] && by_seed[0] != by_seed[2] && by_seed[1] != by_seed[2]);
	CHECK(timer_of(2, 42) == by_node[1]);

	return mem_clean();
}

static int test_memory_per_peer(void)
{
	const uint64_t ring = RR_CONSENSUS_INFLIGHT_MAX * sizeof(uint64_t);
	uint64_t two = group_bytes(2);
	uint64_t most = group_bytes(RR_CONSENSUS_PEERS_MAX);

	CHECK(two != 0 && most >= two + (RR_CONSENSUS_PEERS_MAX - 2u) * ring);

	rr_mem_stats_t s;

	rr_mem_get_stats(RR_MEM_CONSENSUS, &s);
	CHECK(s.used_bytes == 0);
	return 0;
}

/* Admitted nodes fill the node table; one more is refused. */
static int test_admit_full_table(void)
{
	fake_t f;
	rr_consensus_config_t cfg;
	rr_consensus_t *c = NULL;

	fake_config(&f, &cfg);
	CHECK(rr_consensus_create(&cfg, &c) == RR_OK);
	CHECK(rr_consensus_member_known(c, 1) && !rr_consensus_member_known(c, 2));

	for (int32_t id = 2; id <= (int32_t) RR_CONSENSUS_MEMBERS_MAX; id++) {
		CHECK(rr_consensus_member_admit(c, id) == RR_OK);
	}

	CHECK(rr_consensus_member_admit(c, 1000) == RR_ERR_INVALID);
	CHECK(!rr_consensus_member_known(c, 1000) && rr_consensus_member_known(c, 2));
	rr_consensus_destroy(c);

	/* The node table grows by realloc, which counts as an allocation: only the bytes balance. */
	rr_mem_stats_t s;

	rr_mem_get_stats(RR_MEM_CONSENSUS, &s);
	CHECK(s.used_bytes == 0);
	return 0;
}

int main(void)
{
	int rc = test_create_rules() | test_single_voter() | test_group_commit() | test_restart() |
	         test_write_failure() | test_write_full() | test_election_timer() |
	         test_memory_per_peer() | test_admit_full_table() | test_write_full_cut() |
	         test_rewrite_from();

	if (rc == 0) {
		puts("consensus ok");
	}

	return rc;
}
