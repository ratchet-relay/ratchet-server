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
} fake_t;

static rr_status_t fake_write(void *ctx, const rr_consensus_entry_t *e)
{
	fake_t *f = ctx;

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

static rr_status_t fake_apply(void *ctx, const rr_consensus_entry_t *e)
{
	fake_t *f = ctx;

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
	         test_write_failure() | test_election_timer() | test_memory_per_peer() |
	         test_admit_full_table();

	if (rc == 0) {
		puts("consensus ok");
	}

	return rc;
}
