/* SPDX-License-Identifier: AGPL-3.0-only */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ratchet/consensus/consensus.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/config_payload.h"
#include "ratchet/format/txlog_entry.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define NODES 3 /* the nodes that start together */
#define MAXN 5  /* room for two nodes that join */
#define MAX_LOG 512
#define MAX_MSGS 4096
#define PAYLOAD 40u
#define ENTRY_MAX RR_CONFIG_PAYLOAD_MAX_BYTES /* a CONFIG entry with the longest host */
#define STEP_US 10000u
#define LATENCY_US 20000u

/* A three-node cluster in one process. A fake clock, an in-memory network and one in-memory log
 * per node. The writer is instant: entries are durable at the start of the next step. */

typedef struct log_entry {
	uint64_t term;
	uint8_t kind;
	uint8_t tag;
	uint32_t len;
	uint8_t data[ENTRY_MAX];
} log_entry_t;

_Static_assert(ENTRY_MAX >= PAYLOAD, "a test entry fits the log");

typedef struct applied_entry {
	uint64_t index;
	uint64_t term;
	uint8_t kind;
	uint8_t tag;
} applied_entry_t;

typedef struct sim sim_t;

typedef struct node {
	sim_t *sim;
	int32_t id;
	rr_consensus_t *c;
	log_entry_t log[MAX_LOG];
	size_t log_n;
	uint64_t synced;
	applied_entry_t applied[MAX_LOG];
	size_t applied_n;
	uint64_t term;
	int32_t vote;
	size_t truncates;
	size_t truncated_entries;
	size_t reads;
	size_t reads_entries;
	size_t reads_single; /* reads of one entry with no byte cap: a term or a config lookup */
	size_t ev_n;         /* membership events seen */
	struct {
		int added;
		int32_t id;
		uint16_t port;
		char host[RR_NODE_HOST_MAX + 1];
	} ev[8];
	size_t snap_calls[MAXN + 1]; /* snapshot_chunk calls, by target node */
	uint64_t snap_index;         /* the snapshot index of the last call */
	size_t waits;                /* calls of wait_synced */
	int hold_sync;               /* the writer is slow: synced does not move */
	uint64_t gone_below;         /* the log files below this index are deleted */
	size_t gone_reads;           /* reads of a deleted entry */
	rr_status_t read_fail;       /* what every read returns, RR_OK to read */
	uint64_t io_once_at;         /* the next read of this one entry fails, once. 0 for none */
	int down;
	uint8_t stop_tag;  /* the apply switches itself off after this tag, 0 for never */
	size_t snap_total; /* the size of the snapshot stream that this node serves, 0 for none */
	size_t snap_chunk; /* the most bytes it gives per call */
	int snap_fail;     /* the op fails */
	/* The receiving ops of a joiner. */
	int rx_real;
	uint8_t jrx[8192];
	size_t jrx_next;        /* the offset that the store expects */
	size_t jrx_stores;      /* store calls */
	size_t jrx_zero_stores; /* store calls at offset 0 */
	size_t jrx_loads;       /* load calls */
	size_t jrx_bad;         /* chunks out of order or bytes that are wrong */
	int store_fail;         /* store calls to refuse */
	int load_fail;          /* load calls to refuse */
	int load_stop;          /* a refusal is RR_ERR_IO: the old state is gone */
	uint64_t loaded_index;
	int hold_written; /* the written index is written, not every applied entry */
	uint64_t written;
	int keep_all;          /* the apply keeps every entry it may keep, whatever the written index */
	int never_keep;        /* the apply keeps no entry */
	size_t no_keep;        /* applies told may_keep false */
	size_t tick_bytes;     /* payload bytes applied in the tick that runs */
	size_t tick_bytes_max; /* the most of any tick */
	uint64_t nomem_at;     /* a read from this index on fails for lack of memory, 0 for none */
	size_t failed_reads;
} node_t;

#define SNAP_MAX 8192u

/* The receiving side of a snapshot, played by the test: the leader's chunks are checked here. */
typedef struct snap_rx {
	uint8_t data[SNAP_MAX];
	size_t next;       /* the offset that it expects */
	size_t chunks;     /* chunks taken */
	size_t complete;   /* streams that reached the last chunk */
	size_t bad;        /* streams whose bytes are wrong */
	size_t bad_offset; /* chunks refused because of their offset */
	size_t overlap;    /* chunks that went out while the last one was not answered */
	size_t skip;       /* chunks to take before the loss starts */
	size_t drop;       /* chunks to lose, after skip */
	size_t too_soon;   /* chunks that came right after a refusal */
	int refused;       /* the last answer was a refusal */
	uint64_t refused_us;
	int pending; /* a chunk was taken and its answer has not reached the leader yet */
	uint64_t pending_us;
} snap_rx_t;

typedef struct net_msg {
	int used;
	int32_t from;
	int32_t to;
	uint64_t due_us;
	rr_consensus_msg_t m;
	rr_consensus_entry_t *entries;
	uint8_t *bytes;
} net_msg_t;

struct sim {
	uint64_t now_us;
	node_t nodes[MAXN];
	int count; /* nodes started */
	net_msg_t msgs[MAX_MSGS];
	int cut[MAXN + 1][MAXN + 1]; /* cut[a][b]: messages from a to b are lost */
	size_t max_append_bytes;
	size_t append_msgs;
	size_t no_prev_term;           /* AppendEntries that name a previous entry but give it term 0 */
	size_t append_tries[MAXN + 1]; /* AppendEntries with entries, by target, even if lost */
	uint64_t append_id[MAXN + 1];  /* the id of the last AppendEntries, by target */
	snap_rx_t rx;
	int joiner_rx;       /* a joiner starts with the receiving ops */
	int32_t snap_drop;   /* the voter that a loaded snapshot's group leaves out, 0 for node 3 */
	uint64_t pin_bytes;  /* of the nodes that start, 0 for the default */
	uint32_t request_ms; /* the heartbeat interval of the nodes that start, 0 for the default */
};

static node_t *node_by_id(sim_t *s, int32_t id)
{
	return &s->nodes[id - 1];
}

static rr_status_t op_write(void *ctx, const rr_consensus_entry_t *e)
{
	node_t *n = ctx;

	if (e->index != n->log_n + 1 || n->log_n == MAX_LOG || e->payload_len > ENTRY_MAX) {
		return RR_ERR_INVALID;
	}

	log_entry_t *l = &n->log[n->log_n++];

	l->term = e->term;
	l->kind = e->kind;
	l->len = e->payload_len;
	l->tag = e->payload_len > 0 ? e->payload[0] : 0;
	memcpy(l->data, e->payload, e->payload_len);

	return RR_OK;
}

static rr_status_t op_wait_synced(void *ctx, uint64_t index)
{
	node_t *n = ctx;

	n->waits++;

	if (!n->hold_sync) {
		n->synced = n->log_n;
	}

	return n->synced >= index ? RR_OK : RR_ERR_IO;
}

static uint64_t op_synced_index(void *ctx)
{
	node_t *n = ctx;

	return n->synced;
}

static uint64_t op_written_index(void *ctx)
{
	node_t *n = ctx;

	return n->hold_written ? n->written : UINT64_MAX;
}

static rr_status_t op_apply(void *ctx, const rr_consensus_entry_t *e, bool may_keep, bool *kept)
{
	node_t *n = ctx;

	if (n->applied_n == MAX_LOG) {
		return RR_ERR_IO;
	}

	*kept = may_keep && (n->hold_written || n->keep_all) && !n->never_keep;
	n->no_keep += may_keep ? 0u : 1u;
	n->tick_bytes += e->payload_len;

	if (n->tick_bytes > n->tick_bytes_max) {
		n->tick_bytes_max = n->tick_bytes;
	}

	applied_entry_t *a = &n->applied[n->applied_n++];

	a->index = e->index;
	a->term = e->term;
	a->kind = e->kind;
	a->tag = e->payload_len > 0 ? e->payload[0] : 0;

	if (n->stop_tag != 0 && a->kind == RR_TXLOG_COMMIT && a->tag == n->stop_tag) {
		rr_consensus_set_apply_enabled(n->c, false);
	}

	return RR_OK;
}

static void op_member_event(void *ctx, int added, const rr_consensus_member_t *m)
{
	node_t *n = ctx;

	if (n->ev_n < sizeof(n->ev) / sizeof(n->ev[0])) {
		n->ev[n->ev_n].added = added;
		n->ev[n->ev_n].id = m->id;
		n->ev[n->ev_n].port = m->port;
		memcpy(n->ev[n->ev_n].host, m->host, sizeof(m->host));
		n->ev_n++;
	}
}

static rr_status_t op_persist(void *ctx, uint64_t term, int32_t vote)
{
	node_t *n = ctx;

	n->term = term;
	n->vote = vote;

	return RR_OK;
}

static uint64_t op_clock(void *ctx)
{
	node_t *n = ctx;

	return n->sim->now_us;
}

static rr_status_t op_truncate(void *ctx, uint64_t from_index)
{
	node_t *n = ctx;

	if (from_index == 0 || from_index > n->log_n + 1) {
		return RR_ERR_INVALID;
	}

	n->truncated_entries += n->log_n - (from_index - 1);
	n->log_n = from_index - 1;

	if (n->synced > n->log_n) {
		n->synced = n->log_n;
	}

	n->truncates++;

	return RR_OK;
}

static rr_status_t op_read(void *ctx, uint64_t first, uint32_t max_entries, uint32_t max_bytes,
                           rr_consensus_read_fn visit, void *visit_ctx)
{
	node_t *n = ctx;
	uint64_t bytes = 0;

	if (first != 0 && first < n->gone_below) {
		if (++n->gone_reads > 100000) {
			fprintf(stderr, "FAIL the leader reads a deleted entry for ever\n");
			exit(1);
		}

		return RR_ERR_NOT_FOUND;
	}

	if (first == 0 || first > n->log_n) {
		return RR_ERR_NOT_FOUND;
	}

	if (n->read_fail != RR_OK) {
		n->failed_reads++;

		return n->read_fail;
	}

	if (first == n->io_once_at && max_entries == 1) {
		n->io_once_at = 0;

		return RR_ERR_IO;
	}

	if (n->nomem_at != 0 && first >= n->nomem_at) {
		n->failed_reads++;

		return RR_ERR_NOMEM;
	}

	n->reads++;
	n->reads_single += max_entries == 1 && max_bytes == UINT32_MAX ? 1u : 0u;

	for (uint32_t i = 0; i < max_entries && first + i <= n->log_n; i++) {
		const log_entry_t *l = &n->log[first + i - 1];

		if (i > 0 && bytes + l->len > max_bytes) {
			break;
		}

		rr_consensus_entry_t e = {.index = first + i,
		                          .term = l->term,
		                          .kind = l->kind,
		                          .payload = l->data,
		                          .payload_len = l->len};
		rr_status_t st = visit(visit_ctx, &e);

		if (st != RR_OK) {
			return st;
		}

		bytes += l->len;
		n->reads_entries++;
	}

	return RR_OK;
}

static uint8_t snap_byte(size_t i)
{
	return (uint8_t) (i * 7u + 3u);
}

static rr_status_t op_snapshot_chunk(void *ctx, int32_t to, uint64_t snapshot_index,
                                     uint64_t offset, uint8_t *buf, size_t cap, size_t *len,
                                     bool *last)
{
	node_t *n = ctx;

	n->snap_calls[to]++;
	n->snap_index = snapshot_index;

	if (n->snap_total == 0 || n->snap_fail || offset > n->snap_total) {
		return RR_ERR_TIMEOUT;
	}

	size_t take = n->snap_total - (size_t) offset;

	take = take < n->snap_chunk ? take : n->snap_chunk;
	take = take < cap ? take : cap;

	for (size_t i = 0; i < take; i++) {
		buf[i] = snap_byte((size_t) offset + i);
	}

	*len = take;
	*last = offset + take == n->snap_total;

	return RR_OK;
}

static rr_status_t op_snapshot_store(void *ctx, uint64_t snapshot_index, uint64_t offset,
                                     const uint8_t *data, size_t len, bool last)
{
	node_t *n = ctx;

	RR_UNUSED(snapshot_index);
	RR_UNUSED(last);
	n->jrx_stores++;

	if (offset == 0) {
		n->jrx_zero_stores++;
	}

	if (n->store_fail > 0) {
		n->store_fail--;

		return RR_ERR_IO;
	}

	if (offset != n->jrx_next || offset + len > sizeof(n->jrx)) {
		n->jrx_bad++;

		return RR_ERR_INVALID;
	}

	memcpy(n->jrx + offset, data, len);
	n->jrx_next += len;

	return RR_OK;
}

static void op_snapshot_clear(void *ctx)
{
	node_t *n = ctx;

	n->jrx_next = 0;
}

/* The new state: the log holds index entries, and the group is the voters but snap_drop. */
static rr_status_t op_snapshot_load(void *ctx, uint64_t index, uint64_t term,
                                    rr_consensus_member_t *members, size_t max, size_t *count)
{
	node_t *n = ctx;

	RR_UNUSED(term);
	n->jrx_loads++;

	if (n->load_fail > 0) {
		n->load_fail--;

		return n->load_stop ? RR_ERR_IO : RR_ERR_TIMEOUT;
	}

	for (size_t i = 0; i < n->jrx_next; i++) {
		if (n->jrx[i] != snap_byte(i)) {
			n->jrx_bad++;

			return RR_ERR_INVALID;
		}
	}

	if (index > MAX_LOG || max < 2) {
		return RR_ERR_INVALID;
	}

	memset(n->log, 0, index * sizeof(n->log[0]));
	n->log_n = index;
	n->synced = index;
	n->loaded_index = index;
	int32_t drop = n->sim->snap_drop != 0 ? n->sim->snap_drop : 3;
	size_t kept = 0;

	memset(members, 0, 2 * sizeof(*members));

	for (int32_t id = 1; id <= NODES; id++) {
		if (id != drop) {
			members[kept].id = id;
			members[kept++].voting = 1;
		}
	}

	*count = kept;

	return RR_OK;
}

static rr_status_t op_send(void *ctx, int32_t to, const rr_consensus_msg_t *m);

/* The follower of the test: it takes the chunk in order and answers, or says where it is. */
static rr_status_t snap_rx_req(node_t *n, int32_t to, const rr_consensus_msg_t *m)
{
	sim_t *s = n->sim;
	snap_rx_t *rx = &s->rx;
	rr_consensus_msg_t out;

	if (s->cut[n->id][to] || node_by_id(s, to)->down) {
		return RR_OK;
	}

	if (rx->pending && s->now_us - rx->pending_us < 5000000u) {
		rx->overlap++;
	}

	if (rx->refused && s->now_us - rx->refused_us < 900000u) {
		rx->too_soon++;
	}

	rx->refused = 0;

	if (rx->skip > 0) {
		rx->skip--;
	} else if (rx->drop > 0) {
		rx->drop--;
		rx->pending = 1;
		rx->pending_us = s->now_us;

		return RR_OK;
	}

	memset(&out, 0, sizeof(out));
	out.type = RR_CONSENSUS_SNAPSHOT_RESP;
	out.term = m->term;
	out.msg_id = m->msg_id;
	out.snapshot_index = m->snapshot_index;
	out.last_chunk = m->last_chunk;

	if (m->chunk_offset != rx->next || rx->next + m->chunk_len > SNAP_MAX) {
		rx->bad_offset++;
		rx->refused = 1;
		rx->refused_us = s->now_us;
		out.chunk_offset = rx->next;
	} else {
		memcpy(rx->data + rx->next, m->chunk, m->chunk_len);
		rx->next += m->chunk_len;
		rx->chunks++;
		out.success = 1;
		out.chunk_offset = rx->next;

		if (m->last_chunk) {
			for (size_t i = 0; i < rx->next; i++) {
				if (rx->data[i] != snap_byte(i)) {
					rx->bad++;
					break;
				}
			}

			rx->complete++;
			rx->next = 0;
		}
	}

	rx->pending = 1;
	rx->pending_us = s->now_us;

	/* The answer travels back as the follower's own message. */
	return op_send(node_by_id(s, to), n->id, &out);
}

static rr_status_t op_send(void *ctx, int32_t to, const rr_consensus_msg_t *m)
{
	node_t *n = ctx;
	sim_t *s = n->sim;

	if (m->type == RR_CONSENSUS_SNAPSHOT_REQ && !node_by_id(s, to)->rx_real) {
		return snap_rx_req(n, to, m);
	}

	if (m->type == RR_CONSENSUS_APPEND_REQ && m->entry_count > 0) {
		s->append_tries[to]++;
	}

	if (m->type == RR_CONSENSUS_APPEND_REQ && m->prev_log_idx > 0 && m->prev_log_term == 0) {
		s->no_prev_term++;
	}

	if (m->type == RR_CONSENSUS_APPEND_REQ) {
		s->append_id[to] = m->msg_id;
	}

	if (s->cut[n->id][to] || node_by_id(s, to)->down) {
		return RR_OK;
	}

	size_t payload_bytes = 0;

	for (uint32_t i = 0; i < m->entry_count; i++) {
		payload_bytes += m->entries[i].payload_len;
	}

	if (m->type == RR_CONSENSUS_APPEND_REQ && m->entry_count > 0) {
		s->append_msgs++;

		if (payload_bytes > s->max_append_bytes) {
			s->max_append_bytes = payload_bytes;
		}
	}

	for (size_t i = 0; i < MAX_MSGS; i++) {
		net_msg_t *q = &s->msgs[i];

		if (q->used) {
			continue;
		}

		q->used = 1;
		q->from = n->id;
		q->to = to;
		q->due_us = s->now_us + LATENCY_US;
		q->m = *m;
		q->entries = NULL;
		q->bytes = NULL;

		if (m->entry_count > 0) {
			q->entries = rr_alloc(RR_MEM_MISC, m->entry_count * sizeof(*q->entries));
			q->bytes = rr_alloc(RR_MEM_MISC, payload_bytes > 0 ? payload_bytes : 1);

			if (q->entries == NULL || q->bytes == NULL) {
				return RR_ERR_NOMEM;
			}

			size_t off = 0;

			for (uint32_t k = 0; k < m->entry_count; k++) {
				q->entries[k] = m->entries[k];
				memcpy(q->bytes + off, m->entries[k].payload, m->entries[k].payload_len);
				q->entries[k].payload = q->bytes + off;
				off += m->entries[k].payload_len;
			}

			q->m.entries = q->entries;
		}

		if (m->type == RR_CONSENSUS_SNAPSHOT_REQ && m->chunk_len > 0) {
			q->bytes = rr_alloc(RR_MEM_MISC, m->chunk_len);

			if (q->bytes == NULL) {
				return RR_ERR_NOMEM;
			}

			memcpy(q->bytes, m->chunk, m->chunk_len);
			q->m.chunk = q->bytes;
		}

		return RR_OK;
	}

	return RR_ERR_NOMEM;
}

static void msg_free(net_msg_t *q)
{
	rr_free(q->entries);
	rr_free(q->bytes);
	memset(q, 0, sizeof(*q));
}

static int node_start(sim_t *s, int32_t id, uint64_t window_bytes, uint32_t append_bytes)
{
	node_t *n = node_by_id(s, id);
	int32_t peers[NODES - 1];
	size_t pc = 0;
	rr_consensus_config_t cfg = {0};

	n->sim = s;
	n->id = id;
	n->vote = -1;

	for (int32_t p = 1; p <= NODES; p++) {
		if (p != id) {
			peers[pc++] = p;
		}
	}

	cfg.node_id = id;
	cfg.vote = -1;
	cfg.peers = peers;
	cfg.peer_count = pc;
	cfg.window_bytes = window_bytes;
	cfg.pin_bytes = s->pin_bytes;
	cfg.append_bytes = append_bytes;
	cfg.request_timeout_ms = s->request_ms;
	cfg.ops.write = op_write;
	cfg.ops.wait_synced = op_wait_synced;
	cfg.ops.synced_index = op_synced_index;
	cfg.ops.apply = op_apply;
	cfg.ops.persist = op_persist;
	cfg.ops.monotonic_us = op_clock;
	cfg.ops.truncate = op_truncate;
	cfg.ops.read = op_read;
	cfg.ops.send = op_send;
	cfg.ops.member_event = op_member_event;
	cfg.ops.snapshot_chunk = op_snapshot_chunk;
	cfg.ops.written_index = op_written_index;
	cfg.ops.ctx = n;
	CHECK(rr_consensus_create(&cfg, &n->c) == RR_OK);
	CHECK(rr_consensus_start(n->c) == RR_OK);

	if (id > s->count) {
		s->count = id;
	}

	return 0;
}

/* A node that joins a running group: it knows voters 1 to last and itself, without a vote. */
static int node_start_seeded(sim_t *s, int32_t id, int32_t last)
{
	node_t *n = node_by_id(s, id);
	rr_consensus_member_t members[MAXN];
	rr_consensus_config_t cfg = {0};
	size_t mc = 0;

	n->sim = s;
	n->id = id;
	n->vote = -1;
	memset(members, 0, sizeof(members));

	for (int32_t p = 1; p <= last; p++) {
		members[mc].id = p;
		members[mc++].voting = 1;
	}

	members[mc].id = id;
	members[mc++].voting = 0;
	cfg.node_id = id;
	cfg.vote = -1;
	cfg.members = members;
	cfg.member_count = mc;
	cfg.ops.write = op_write;
	cfg.ops.wait_synced = op_wait_synced;
	cfg.ops.synced_index = op_synced_index;
	cfg.ops.apply = op_apply;
	cfg.ops.persist = op_persist;
	cfg.ops.monotonic_us = op_clock;
	cfg.ops.truncate = op_truncate;
	cfg.ops.read = op_read;
	cfg.ops.send = op_send;
	cfg.ops.member_event = op_member_event;

	if (s->joiner_rx) {
		n->rx_real = 1;
		cfg.ops.snapshot_store = op_snapshot_store;
		cfg.ops.snapshot_clear = op_snapshot_clear;
		cfg.ops.snapshot_load = op_snapshot_load;
	}

	cfg.ops.ctx = n;
	CHECK(rr_consensus_create(&cfg, &n->c) == RR_OK);
	CHECK(rr_consensus_start(n->c) == RR_OK);
	s->count = id;

	return 0;
}

static int node_start_joiner(sim_t *s, int32_t id)
{
	return node_start_seeded(s, id, NODES);
}

static int sim_step(sim_t *s)
{
	s->now_us += STEP_US;

	for (int32_t id = 1; id <= s->count; id++) {
		node_t *n = node_by_id(s, id);

		if (n->down) {
			continue;
		}

		if (!n->hold_sync) {
			n->synced = n->log_n;
		}

		for (size_t i = 0; i < MAX_MSGS; i++) {
			net_msg_t *q = &s->msgs[i];

			if (!q->used || q->to != id || q->due_us > s->now_us) {
				continue;
			}

			rr_consensus_msg_t m = q->m;
			int32_t from = q->from;

			if (m.type == RR_CONSENSUS_SNAPSHOT_RESP) {
				s->rx.pending = 0;
			}

			rr_status_t rst = rr_consensus_recv(n->c, from, &m);

			/* A node that is not in the group is refused, as the link would be. */
			CHECK(rst == RR_OK || rst == RR_ERR_INVALID);
			msg_free(q);
		}

		n->tick_bytes = 0;
		CHECK(rr_consensus_tick(n->c) == RR_OK);
	}

	return 0;
}

static int sim_run(sim_t *s, unsigned ms)
{
	for (unsigned t = 0; t < ms; t += STEP_US / 1000u) {
		if (sim_step(s) != 0) {
			return 1;
		}
	}

	return 0;
}

static node_t *leader_of(sim_t *s)
{
	node_t *found = NULL;

	for (int i = 0; i < s->count; i++) {
		node_t *n = &s->nodes[i];

		if (!n->down && rr_consensus_is_leader(n->c)) {
			if (found != NULL && rr_consensus_term(n->c) == rr_consensus_term(found->c)) {
				return NULL;
			}

			if (found == NULL || rr_consensus_term(n->c) > rr_consensus_term(found->c)) {
				found = n;
			}
		}
	}

	return found;
}

static rr_status_t fill_tag(void *ctx, uint8_t *out, size_t len)
{
	memset(out, *(const uint8_t *) ctx, len);

	return RR_OK;
}

static int propose_tag(node_t *n, uint8_t tag)
{
	uint64_t index = 0;

	CHECK(rr_consensus_propose(n->c, RR_TXLOG_COMMIT, PAYLOAD, fill_tag, &tag, &index) == RR_OK);

	return 0;
}

static void sim_free(sim_t *s)
{
	for (int i = 0; i < s->count; i++) {
		rr_consensus_destroy(s->nodes[i].c);
	}

	for (size_t i = 0; i < MAX_MSGS; i++) {
		if (s->msgs[i].used) {
			msg_free(&s->msgs[i]);
		}
	}
}

static int mem_clean(void)
{
	rr_mem_stats_t m;

	rr_mem_get_total_stats(&m);
	CHECK(m.used_bytes == 0);

	return 0;
}

/* Every node that is up applied the same entries in the same order. */
static int same_applied(sim_t *s, const node_t *a, const node_t *b)
{
	RR_UNUSED(s);
	CHECK(a->applied_n == b->applied_n);

	for (size_t i = 0; i < a->applied_n; i++) {
		CHECK(a->applied[i].index == b->applied[i].index);
		CHECK(a->applied[i].term == b->applied[i].term);
		CHECK(a->applied[i].kind == b->applied[i].kind);
		CHECK(a->applied[i].tag == b->applied[i].tag);
	}

	return 0;
}

static int tag_applied(const node_t *n, uint8_t tag)
{
	for (size_t i = 0; i < n->applied_n; i++) {
		if (n->applied[i].kind == RR_TXLOG_COMMIT && n->applied[i].tag == tag) {
			return 1;
		}
	}

	return 0;
}

static sim_t g_sim;

static int test_election_and_replication(void)
{
	sim_t *s = &g_sim;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(leader_of(s) == NULL);
	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	for (int i = 0; i < NODES; i++) {
		CHECK(rr_consensus_term(s->nodes[i].c) == rr_consensus_term(l->c));
		CHECK(s->nodes[i].term >= 1);
	}

	for (uint8_t t = 1; t <= 50; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 3000) == 0);
	CHECK(l->applied_n == 51);

	for (int i = 0; i < NODES; i++) {
		CHECK(same_applied(s, l, &s->nodes[i]) == 0);
	}

	uint8_t tag = 1;
	uint64_t index = 0;

	CHECK(rr_consensus_propose(s->nodes[l->id % NODES].c, RR_TXLOG_COMMIT, PAYLOAD, fill_tag, &tag,
	                           &index) == RR_ERR_DENIED);

	sim_free(s);

	return mem_clean();
}

static int test_failover_truncates_stale_tail(void)
{
	sim_t *s = &g_sim;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *old = leader_of(s);

	CHECK(old != NULL);
	CHECK(propose_tag(old, 1) == 0 && sim_run(s, 2000) == 0);

	for (int32_t id = 1; id <= NODES; id++) {
		s->cut[old->id][id] = 1;
		s->cut[id][old->id] = 1;
	}

	/* The cut-off leader accepts entries that no one else will ever see. */
	for (uint8_t t = 100; t < 105; t++) {
		CHECK(propose_tag(old, t) == 0);
	}

	CHECK(sim_run(s, 6000) == 0);

	node_t *next = NULL;

	for (int i = 0; i < NODES; i++) {
		node_t *n = &s->nodes[i];

		if (n != old && rr_consensus_is_leader(n->c)) {
			next = n;
		}
	}

	CHECK(next != NULL && rr_consensus_term(next->c) > 1);

	for (uint8_t t = 10; t < 20; t++) {
		CHECK(propose_tag(next, t) == 0);
	}

	CHECK(sim_run(s, 2000) == 0);
	CHECK(tag_applied(next, 19) && !tag_applied(old, 19));
	CHECK(old->log_n >= 6);

	memset(s->cut, 0, sizeof(s->cut));
	CHECK(sim_run(s, 6000) == 0);

	CHECK(old->truncates > 0 && old->truncated_entries >= old->truncates);
	CHECK(leader_of(s) != NULL && !rr_consensus_is_leader(old->c));

	for (int i = 0; i < NODES; i++) {
		CHECK(same_applied(s, next, &s->nodes[i]) == 0);
		CHECK(s->nodes[i].log_n == next->log_n);
		CHECK(tag_applied(&s->nodes[i], 19) && !tag_applied(&s->nodes[i], 100));

		for (size_t k = 0; k < next->log_n; k++) {
			CHECK(s->nodes[i].log[k].term == next->log[k].term);
			CHECK(s->nodes[i].log[k].tag == next->log[k].tag);
		}
	}

	sim_free(s);

	return mem_clean();
}

typedef struct confirm {
	int calls;
	int ok;
} confirm_t;

static void on_confirm(void *ctx, bool ok)
{
	confirm_t *k = ctx;

	k->calls++;
	k->ok += ok ? 1 : 0;
}

/* A leader confirms with a quorum. One that is cut off never confirms, and learns it lost. */
static int test_read_confirm(void)
{
	sim_t *s = &g_sim;
	confirm_t k = {0, 0};

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *old = leader_of(s);

	CHECK(old != NULL);

	for (int i = 0; i < NODES; i++) {
		if (&s->nodes[i] != old) {
			CHECK(rr_consensus_read_confirm(s->nodes[i].c, on_confirm, &k) == RR_ERR_DENIED);
		}
	}

	CHECK(rr_consensus_read_confirm(old->c, NULL, &k) == RR_ERR_INVALID);
	CHECK(propose_tag(old, 1) == 0);

	uint64_t last = rr_consensus_applied_index(old->c) + 1u;

	CHECK(rr_consensus_read_confirm(old->c, on_confirm, &k) == RR_OK);
	CHECK(rr_consensus_read_confirm(old->c, on_confirm, &k) == RR_ERR_LIMIT);
	CHECK(k.calls == 0);
	CHECK(sim_run(s, 2000) == 0);
	CHECK(k.calls == 1 && k.ok == 1 && rr_consensus_applied_index(old->c) >= last);

	for (int32_t id = 1; id <= NODES; id++) {
		s->cut[old->id][id] = 1;
		s->cut[id][old->id] = 1;
	}

	CHECK(rr_consensus_read_confirm(old->c, on_confirm, &k) == RR_OK);
	CHECK(sim_run(s, 6000) == 0);
	CHECK(k.ok == 1);

	memset(s->cut, 0, sizeof(s->cut));
	CHECK(sim_run(s, 6000) == 0);
	CHECK(!rr_consensus_is_leader(old->c) && k.calls == 2 && k.ok == 1);

	/* A confirmation that still waits when the node is destroyed is not reported. */
	node_t *now = leader_of(s);

	CHECK(now != NULL && rr_consensus_read_confirm(now->c, on_confirm, &k) == RR_OK);
	sim_free(s);
	CHECK(k.calls == 2);
	return mem_clean();
}

static int test_lagging_follower_reads_the_log(void)
{
	sim_t *s = &g_sim;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 256, 200) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	node_t *lag = &s->nodes[l->id % NODES];

	lag->down = 1;

	for (int round = 0; round < 10; round++) {
		for (uint8_t t = 1; t <= 10; t++) {
			CHECK(propose_tag(l, (uint8_t) (round * 10 + t)) == 0);
		}

		CHECK(sim_run(s, 200) == 0);
	}

	CHECK(l->applied_n == 101 && lag->applied_n == 1);

	size_t reads_before = l->reads;
	size_t entries_before = l->reads_entries;

	lag->down = 0;
	CHECK(sim_run(s, 6000) == 0);

	CHECK(l->reads > reads_before);
	CHECK(l->reads_entries - entries_before > 2 * (l->reads - reads_before));
	CHECK(s->max_append_bytes <= 200);
	CHECK(s->append_msgs > 10);
	CHECK(same_applied(s, l, lag) == 0);

	sim_free(s);

	return mem_clean();
}

static uint64_t consensus_bytes(void)
{
	rr_mem_stats_t m;

	rr_mem_get_stats(RR_MEM_CONSENSUS, &m);
	return m.used_bytes;
}

/*
 * Entries applied above the written index stay in memory past the window's byte cap until the
 * written index passes them, and no longer; the window itself still trims at the cap, so a
 * lagging follower is sent the older entries from the log. Destroy frees what is still kept.
 */
static int test_unwritten_entries_stay_until_written(void)
{
	sim_t *s = &g_sim;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 256, 200) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	node_t *lag = &s->nodes[l->id % NODES];

	l->hold_written = 1;
	l->written = l->applied[l->applied_n - 1].index;
	lag->down = 1;

	uint64_t before = consensus_bytes();

	for (uint8_t t = 1; t <= 100; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 2000) == 0);
	CHECK(l->applied_n == 101 && lag->applied_n == 1);

	/* 100 entries of PAYLOAD bytes, kept while the window holds about 256 bytes. */
	uint64_t kept = consensus_bytes() - before;

	CHECK(kept >= 100u * PAYLOAD);

	size_t entries_before = l->reads_entries;

	lag->down = 0;
	CHECK(sim_run(s, 6000) == 0);
	CHECK(l->reads_entries - entries_before >= 90u);
	CHECK(same_applied(s, l, lag) == 0);

	/* Half of them written: about half the bytes go. */
	l->written = l->applied[50].index;
	CHECK(sim_run(s, 100) == 0);
	CHECK(consensus_bytes() - before < kept - 40u * PAYLOAD);
	CHECK(consensus_bytes() - before > 40u * PAYLOAD);

	/* The rest stay kept at destroy. */
	sim_free(s);

	return mem_clean();
}

/* An entry the apply did not keep is not held past the window's byte cap, written or not. */
static int test_an_entry_not_kept_is_trimmed(void)
{
	sim_t *s = &g_sim;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 256, 200) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	node_t *lag = &s->nodes[l->id % NODES];

	l->hold_written = 1;
	l->never_keep = 1;
	l->written = l->applied[l->applied_n - 1].index;
	lag->down = 1;

	uint64_t before = consensus_bytes();

	for (uint8_t t = 1; t <= 100; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 2000) == 0);
	CHECK(l->applied_n == 101 && l->no_keep == 0);
	CHECK(consensus_bytes() - before < 50u * PAYLOAD);

	sim_free(s);

	return mem_clean();
}

/*
 * The apply is told may_keep false once the kept entries reach pin_bytes, and not before: a tick
 * that applies more than the budget while the written index follows never hears it.
 */
static int test_kept_entries_stay_within_the_budget(void)
{
	sim_t *s = &g_sim;
	const uint64_t budget = 4u * PAYLOAD;

	memset(s, 0, sizeof(*s));
	s->pin_bytes = budget;

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);
	l->keep_all = 1;
	l->tick_bytes_max = 0;
	CHECK(rr_consensus_set_apply_enabled(l->c, false) == RR_OK);

	for (uint8_t t = 1; t <= 30; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 1000) == 0);
	CHECK(l->applied_n == 1);
	CHECK(rr_consensus_set_apply_enabled(l->c, true) == RR_OK);
	CHECK(sim_run(s, 100) == 0);
	CHECK(l->applied_n == 31);

	/* The premise: one tick applied more than three budgets. */
	CHECK(l->tick_bytes_max > 3u * budget);
	CHECK(l->no_keep == 0);

	/* The written index stands: four entries fit the budget, the next six are refused. */
	l->keep_all = 0;
	l->hold_written = 1;
	l->written = l->applied[l->applied_n - 1].index;
	CHECK(sim_run(s, 100) == 0);

	for (uint8_t t = 31; t <= 40; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 1000) == 0);
	CHECK(l->applied_n == 41 && l->no_keep == 6);

	/* It passes them: the next entry may be kept again. */
	l->written = l->applied[l->applied_n - 1].index;
	CHECK(propose_tag(l, 41) == 0);
	CHECK(sim_run(s, 1000) == 0);
	CHECK(l->applied_n == 42 && l->no_keep == 6);

	sim_free(s);

	return mem_clean();
}

/* An entry larger than the budget may be kept when nothing else is. */
static int test_an_entry_above_the_budget_is_kept_alone(void)
{
	sim_t *s = &g_sim;

	memset(s, 0, sizeof(*s));
	s->pin_bytes = PAYLOAD / 2u;

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);
	l->hold_written = 1;
	l->written = l->applied[l->applied_n - 1].index;
	CHECK(propose_tag(l, 1) == 0);
	CHECK(sim_run(s, 1000) == 0);
	CHECK(l->applied_n == 2 && l->no_keep == 0);
	CHECK(propose_tag(l, 2) == 0);
	CHECK(sim_run(s, 1000) == 0);
	CHECK(l->applied_n == 3 && l->no_keep == 1);

	sim_free(s);

	return mem_clean();
}

/* A voter starts again with nothing: it knows the other voters and has no vote of its own. */
static int node_restart_empty(sim_t *s, int32_t id)
{
	node_t *n = node_by_id(s, id);
	rr_consensus_member_t members[NODES];
	rr_consensus_config_t cfg = {0};

	rr_consensus_destroy(n->c);
	memset(n, 0, sizeof(*n));
	n->sim = s;
	n->id = id;
	n->vote = -1;
	memset(members, 0, sizeof(members));

	for (int32_t p = 1; p <= NODES; p++) {
		members[p - 1].id = p;
		members[p - 1].voting = p != id;
	}

	cfg.node_id = id;
	cfg.vote = -1;
	cfg.members = members;
	cfg.member_count = NODES;
	cfg.ops.write = op_write;
	cfg.ops.wait_synced = op_wait_synced;
	cfg.ops.synced_index = op_synced_index;
	cfg.ops.apply = op_apply;
	cfg.ops.persist = op_persist;
	cfg.ops.monotonic_us = op_clock;
	cfg.ops.truncate = op_truncate;
	cfg.ops.read = op_read;
	cfg.ops.send = op_send;
	cfg.ops.member_event = op_member_event;
	cfg.ops.ctx = n;
	CHECK(rr_consensus_create(&cfg, &n->c) == RR_OK);
	CHECK(rr_consensus_start(n->c) == RR_OK);

	return 0;
}

/* The leader remembers what a voter acknowledged. The voter loses its log: it gets it again. */
static int test_voter_that_lost_its_log_is_sent_it_again(void)
{
	sim_t *s = &g_sim;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	node_t *lost = &s->nodes[l->id % NODES];
	uint64_t term = rr_consensus_term(l->c);

	for (uint8_t t = 1; t <= 5; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 2000) == 0);
	CHECK(tag_applied(lost, 5));

	CHECK(node_restart_empty(s, lost->id) == 0);
	CHECK(lost->log_n == 0);
	CHECK(sim_run(s, 4000) == 0);

	CHECK(leader_of(s) == l && rr_consensus_term(l->c) == term);
	CHECK(lost->log_n == l->log_n);
	CHECK(same_applied(s, l, lost) == 0);
	CHECK(propose_tag(l, 6) == 0 && sim_run(s, 2000) == 0);
	CHECK(tag_applied(lost, 6));

	sim_free(s);

	return mem_clean();
}

/* The log files are deleted before consensus knows the new floor: the leader goes on. */
static int test_deleted_entry_is_not_sent(void)
{
	sim_t *s = &g_sim;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 256, 200) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	node_t *lag = &s->nodes[l->id % NODES];

	lag->down = 1;

	for (uint8_t t = 1; t <= 40; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 1000) == 0);
	l->gone_below = 30;
	lag->down = 0;
	CHECK(sim_run(s, 100) == 0);
	CHECK(l->gone_reads > 0 && lag->applied_n == 1);

	l->gone_below = 0;
	CHECK(sim_run(s, 6000) == 0);
	CHECK(same_applied(s, leader_of(s), lag) == 0);

	sim_free(s);

	return mem_clean();
}

/* A peer below the log floor needs a snapshot; a peer above it still gets entries. */
static int test_log_floor_needs_snapshot(void)
{
	sim_t *s = &g_sim;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 256, 200) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	node_t *lag = &s->nodes[l->id % NODES];

	lag->down = 1;

	for (uint8_t t = 1; t <= 40; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 1000) == 0);
	CHECK(l->applied_n == 41 && lag->applied_n == 1);

	uint64_t x = l->applied[l->applied_n - 1].index;
	uint64_t term = rr_consensus_term(l->c);

	CHECK(rr_consensus_set_snapshot(l->c, 0, term) == RR_ERR_INVALID);
	CHECK(rr_consensus_set_snapshot(l->c, x + 1, term) == RR_ERR_INVALID);
	CHECK(rr_consensus_set_snapshot(l->c, x, 0) == RR_ERR_INVALID);
	CHECK(rr_consensus_set_snapshot(l->c, x, term) == RR_OK);
	CHECK(rr_consensus_set_snapshot(l->c, x - 1, term) == RR_ERR_INVALID);

	/* The entry before the first one the lagging peer lacks is gone: it needs a snapshot. */
	rr_consensus_set_log_floor(l->c, 2);
	lag->down = 0;
	CHECK(sim_run(s, 3000) == 0);
	CHECK(l->snap_calls[lag->id] > 0 && l->snap_index == x);
	CHECK(l->snap_calls[l->id] == 0);
	CHECK(lag->applied_n == 1);

	/* Floor 1 means nothing is compacted: the peer catches up from the log, no more calls. */
	size_t calls = l->snap_calls[lag->id];

	rr_consensus_set_log_floor(l->c, 1);
	CHECK(sim_run(s, 6000) == 0);
	CHECK(same_applied(s, l, lag) == 0);
	CHECK(l->snap_calls[lag->id] == calls);

	sim_free(s);

	return mem_clean();
}

/* The leader sends the snapshot one chunk at a time, resumes at the follower's offset after a loss.
 */
static int test_snapshot_transfer(void)
{
	sim_t *s = &g_sim;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 256, 200) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	node_t *lag = &s->nodes[l->id % NODES];

	lag->down = 1;

	for (uint8_t t = 1; t <= 40; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 1000) == 0);

	uint64_t x = l->applied[l->applied_n - 1].index;

	CHECK(rr_consensus_set_snapshot(l->c, x, rr_consensus_term(l->c)) == RR_OK);
	rr_consensus_set_log_floor(l->c, 2);
	l->snap_total = 5000;
	l->snap_chunk = 1000;
	l->snap_fail = 1;
	lag->down = 0;

	/* The source fails: calls come, nothing is sent. */
	CHECK(sim_run(s, 2000) == 0);
	CHECK(l->snap_calls[lag->id] > 0 && s->rx.chunks == 0);

	/* The whole stream arrives, in order, one chunk at a time. */
	l->snap_fail = 0;
	CHECK(sim_run(s, 3000) == 0);
	CHECK(s->rx.complete >= 1 && s->rx.bad == 0 && s->rx.chunks >= 5);
	CHECK(s->rx.overlap == 0 && s->rx.bad_offset == 0);

	/* A chunk is lost: the next one is out of order and the follower says where it is. */
	memset(&s->rx, 0, sizeof(s->rx));
	s->rx.skip = 2;
	s->rx.drop = 1;
	CHECK(sim_run(s, 15000) == 0);
	CHECK(s->rx.bad_offset >= 1 && s->rx.complete >= 1 && s->rx.bad == 0);
	CHECK(s->rx.overlap == 0 && s->rx.too_soon == 0);

	sim_free(s);

	return mem_clean();
}

static int has_event(const node_t *n, int added, int32_t id, uint16_t port, const char *host);
static int voting_in_table(const node_t *n, int32_t id, size_t *count);

/* Every entry that the joiner applied is the entry that the leader applied at that index. */
static int tail_matches(const node_t *l, const node_t *j)
{
	for (size_t i = 0; i < j->applied_n; i++) {
		const applied_entry_t *a = &j->applied[i];

		CHECK(a->index >= 1 && a->index <= l->applied_n);
		CHECK(l->applied[a->index - 1].index == a->index);
		CHECK(l->applied[a->index - 1].term == a->term);
		CHECK(l->applied[a->index - 1].tag == a->tag);
	}

	return 0;
}

/* A joiner takes the snapshot: chunks are stored, a failed load starts again at offset 0, the group
 * state is replaced, and the leader's log goes on at the index after the snapshot. */
static int test_snapshot_install(void)
{
	sim_t *s = &g_sim;
	size_t members = 0;
	uint8_t one = snap_byte(0);

	memset(s, 0, sizeof(*s));
	s->joiner_rx = 1;

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	/* The snapshot's group leaves out a voter, never the leader that sends it. */
	s->snap_drop = l->id == 3 ? 1 : 3;

	int32_t keep_a = s->snap_drop == 1 ? 2 : 1;
	int32_t keep_b = 6 - s->snap_drop - keep_a;

	for (uint8_t t = 1; t <= 30; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 1000) == 0);

	uint64_t x = l->applied[l->applied_n - 1].index;

	CHECK(rr_consensus_set_snapshot(l->c, x, rr_consensus_term(l->c)) == RR_OK);
	rr_consensus_set_log_floor(l->c, 2);
	l->snap_total = 5000;
	l->snap_chunk = 1000;
	CHECK(node_start_joiner(s, 4) == 0);

	node_t *j = node_by_id(s, 4);

	/* A snapshot with term 0 is refused before the load op runs. */
	rr_consensus_msg_t bad = {.type = RR_CONSENSUS_SNAPSHOT_REQ,
	                          .term = rr_consensus_term(l->c),
	                          .leader_id = l->id,
	                          .msg_id = 1,
	                          .snapshot_index = x,
	                          .snapshot_term = 0,
	                          .chunk = &one,
	                          .chunk_len = 1,
	                          .last_chunk = 1};

	CHECK(rr_consensus_recv(j->c, l->id, &bad) == RR_OK);
	CHECK(j->jrx_loads == 0 && j->jrx_next == 0 && rr_consensus_applied_index(j->c) == 0);

	/* The first store and the first load are refused. */
	j->store_fail = 1;
	j->load_fail = 1;
	CHECK(rr_consensus_member_add(l->c, 4, "n4.example", 7443, false, 0) == RR_OK);
	CHECK(sim_run(s, 20000) == 0);
	CHECK(j->jrx_bad == 0 && j->jrx_loads == 2 && j->jrx_zero_stores >= 4);
	CHECK(j->loaded_index == x && rr_consensus_applied_index(j->c) >= x);

	/* The group of the snapshot replaced the old one; this node stays, without a vote. */
	CHECK(has_event(j, 0, s->snap_drop, 0, "") && has_event(j, 1, keep_a, 0, "") &&
	      has_event(j, 1, keep_b, 0, ""));
	CHECK(!has_event(j, 0, keep_a, 0, "") && !has_event(j, 0, keep_b, 0, ""));
	CHECK(voting_in_table(j, s->snap_drop, &members) == -1 &&
	      voting_in_table(j, keep_a, &members) == 1 && voting_in_table(j, keep_b, &members) == 1);
	CHECK(voting_in_table(j, 4, &members) == 0);

	/* The log goes on after the snapshot. */
	for (uint8_t t = 40; t <= 45; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 2000) == 0);
	CHECK(j->applied_n > 0 && j->applied[0].index == x + 1);
	CHECK(j->log_n == l->log_n && tail_matches(l, j) == 0);
	CHECK(tag_applied(j, 45));

	sim_free(s);

	return mem_clean();
}

/* A load that fails after it changed the node stops the node. */
static int test_snapshot_load_stops(void)
{
	sim_t *s = &g_sim;

	memset(s, 0, sizeof(*s));
	s->joiner_rx = 1;

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	for (uint8_t t = 1; t <= 30; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 1000) == 0);
	CHECK(rr_consensus_set_snapshot(l->c, l->applied[l->applied_n - 1].index,
	                                rr_consensus_term(l->c)) == RR_OK);
	rr_consensus_set_log_floor(l->c, 2);
	l->snap_total = 5000;
	l->snap_chunk = 1000;
	CHECK(node_start_joiner(s, 4) == 0);

	node_t *j = node_by_id(s, 4);

	j->load_fail = 1;
	j->load_stop = 1;
	CHECK(rr_consensus_member_add(l->c, 4, "n4.example", 7443, false, 0) == RR_OK);

	for (int i = 0; i < 2000 && j->jrx_loads == 0; i++) {
		CHECK(sim_step(s) == 0 || j->jrx_loads > 0);
	}

	CHECK(j->jrx_loads == 1);
	CHECK(rr_consensus_tick(j->c) == RR_ERR_IO);

	sim_free(s);

	return mem_clean();
}

/* A node that was dropped and is added again replays its own removal and return: it goes on. */
static int test_readd_replays_removal(void)
{
	sim_t *s = &g_sim;
	size_t members = 0;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	for (uint8_t t = 1; t <= 5; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(node_start_joiner(s, 4) == 0);
	CHECK(rr_consensus_member_add(l->c, 4, "n4.example", 7443, false, 0) == RR_OK);
	CHECK(sim_run(s, 4000) == 0);
	CHECK(rr_consensus_member_remove(l->c, 4, 0) == RR_OK);
	CHECK(sim_run(s, 2000) == 0);

	/* The node comes back with nothing, under the same id. */
	rr_consensus_destroy(node_by_id(s, 4)->c);
	memset(node_by_id(s, 4), 0, sizeof(node_t));
	CHECK(node_start_joiner(s, 4) == 0);
	CHECK(rr_consensus_member_add(l->c, 4, "n4.example", 7443, false, 0) == RR_OK);

	for (uint8_t t = 10; t <= 12; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 6000) == 0);

	node_t *j = node_by_id(s, 4);

	CHECK(j->log_n == l->log_n && tag_applied(j, 12));
	CHECK(voting_in_table(j, 4, &members) >= 0);

	/* Promoted, it counts its own vote again: it can take over the group. */
	CHECK(rr_consensus_member_promote(l->c, 4, 0) == RR_OK);
	CHECK(sim_run(s, 2000) == 0);
	CHECK(rr_consensus_transfer_leader(l->c, 4) == RR_OK);
	CHECK(sim_run(s, 1000) == 0);
	CHECK(leader_of(s) == j && propose_tag(j, 13) == 0);

	sim_free(s);

	return mem_clean();
}

/* A follower that was down gets the removal of a voter and its return in one batch. */
static int test_readd_reaches_lagging_follower(void)
{
	sim_t *s = &g_sim;
	size_t members = 0;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);
	CHECK(node_start_joiner(s, 4) == 0);
	CHECK(rr_consensus_member_add(l->c, 4, "n4.example", 7443, false, 0) == RR_OK);
	CHECK(sim_run(s, 4000) == 0);
	CHECK(rr_consensus_member_promote(l->c, 4, 0) == RR_OK);
	CHECK(sim_run(s, 2000) == 0);

	node_t *lag = &s->nodes[l->id % NODES];

	CHECK(voting_in_table(lag, 4, &members) == 1);
	lag->down = 1;
	CHECK(rr_consensus_member_remove(l->c, 4, 0) == RR_OK);
	CHECK(sim_run(s, 2000) == 0);
	rr_consensus_destroy(node_by_id(s, 4)->c);
	memset(node_by_id(s, 4), 0, sizeof(node_t));
	CHECK(node_start_joiner(s, 4) == 0);
	CHECK(rr_consensus_member_add(l->c, 4, "n4.example", 7443, false, 0) == RR_OK);
	CHECK(sim_run(s, 4000) == 0);

	lag->down = 0;
	CHECK(sim_run(s, 6000) == 0);
	CHECK(voting_in_table(lag, 4, &members) == 0 && members == 4);
	CHECK(propose_tag(l, 20) == 0);
	CHECK(sim_run(s, 2000) == 0);
	CHECK(tag_applied(lag, 20) && tag_applied(node_by_id(s, 4), 20));

	sim_free(s);

	return mem_clean();
}

/*
 * A joiner starts from today's member list and gets the log from index 1: the add and the promotion
 * of a node that it already lists as a voter come again.
 */
static int test_seeded_voter_replays_its_add(void)
{
	sim_t *s = &g_sim;
	size_t members = 0;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);
	CHECK(node_start_joiner(s, 4) == 0);
	CHECK(rr_consensus_member_add(l->c, 4, "n4.example", 7443, false, 0) == RR_OK);
	CHECK(sim_run(s, 4000) == 0);
	CHECK(rr_consensus_member_promote(l->c, 4, 0) == RR_OK);
	CHECK(sim_run(s, 2000) == 0);
	CHECK(voting_in_table(l, 4, &members) == 1);

	CHECK(node_start_seeded(s, 5, 4) == 0);
	CHECK(rr_consensus_member_add(l->c, 5, "n5.example", 7443, false, 0) == RR_OK);
	CHECK(sim_run(s, 4000) == 0);

	node_t *j = node_by_id(s, 5);

	CHECK(j->log_n == l->log_n);
	CHECK(voting_in_table(j, 4, &members) == 1 && members == 5);
	CHECK(voting_in_table(j, 5, &members) == 0);
	CHECK(propose_tag(l, 30) == 0);
	CHECK(sim_run(s, 2000) == 0);
	CHECK(tag_applied(j, 30));

	sim_free(s);

	return mem_clean();
}

#ifndef NDEBUG
/* Node 5 lists node 4 as a voter that the group never added. Runs in a child: 0 if it went on. */
static int add_above_seed_floor(void)
{
	sim_t *s = &g_sim;
	uint8_t buf[ENTRY_MAX];
	rr_consensus_entry_t e;
	rr_consensus_msg_t m;
	rr_config_change_t ch;
	size_t len = 0;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);
	node_by_id(s, 4)->down = 1;
	CHECK(node_start_seeded(s, 5, 4) == 0);
	CHECK(rr_consensus_member_add(l->c, 5, "n5.example", 7443, false, 0) == RR_OK);
	CHECK(sim_run(s, 4000) == 0);

	node_t *j = node_by_id(s, 5);

	CHECK(j->log_n == l->log_n);
	memset(&ch, 0, sizeof(ch));
	ch.op = RR_CONFIG_ADD_NONVOTING;
	ch.node_id = 4;
	ch.port = 7443;
	snprintf(ch.host, sizeof(ch.host), "n4.example");
	CHECK(rr_config_payload_encode(&ch, buf, &len) == RR_OK);
	memset(&e, 0, sizeof(e));
	e.term = rr_consensus_term(l->c);
	e.kind = RR_TXLOG_CONFIG;
	e.payload = buf;
	e.payload_len = (uint32_t) len;
	memset(&m, 0, sizeof(m));
	m.type = RR_CONSENSUS_APPEND_REQ;
	m.term = rr_consensus_term(l->c);
	m.leader_id = l->id;
	m.prev_log_idx = j->log_n;
	m.prev_log_term = j->log[j->log_n - 1].term;
	m.leader_commit = j->log_n;
	m.entries = &e;
	m.entry_count = 1;
	CHECK(rr_consensus_recv(j->c, l->id, &m) == RR_OK);
	return 0;
}
#endif

/* Past the commit index of its first leader message, the log may not add a voter of the list. */
static int test_seed_floor_ends(void)
{
#ifndef NDEBUG
	int status = 0;

	fflush(NULL);

	pid_t pid = fork();

	CHECK(pid >= 0);

	if (pid == 0) {
		_exit(add_above_seed_floor());
	}

	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
#endif
	return 0;
}

/*
 * A node that is sent its own removal and no later return stops. The leader does not send the
 * removal to a node that it dropped, so the test hands the entry to the node.
 */
static int test_genuine_removal_stops(void)
{
	sim_t *s = &g_sim;
	rr_consensus_entry_t e;
	rr_consensus_msg_t m;
	size_t last = 0;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	for (uint8_t t = 1; t <= 5; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(node_start_joiner(s, 4) == 0);
	CHECK(rr_consensus_member_add(l->c, 4, "n4.example", 7443, false, 0) == RR_OK);
	CHECK(sim_run(s, 4000) == 0);

	node_t *j = node_by_id(s, 4);

	CHECK(j->log_n == l->log_n);
	CHECK(rr_consensus_member_remove(l->c, 4, 0) == RR_OK);
	CHECK(sim_run(s, 2000) == 0);
	CHECK(j->log_n + 1 == l->log_n && l->log[l->log_n - 1].kind == RR_TXLOG_CONFIG);

	last = l->log_n;
	memset(&e, 0, sizeof(e));
	e.term = l->log[last - 1].term;
	e.kind = l->log[last - 1].kind;
	e.payload = l->log[last - 1].data;
	e.payload_len = l->log[last - 1].len;

	memset(&m, 0, sizeof(m));
	m.type = RR_CONSENSUS_APPEND_REQ;
	m.term = rr_consensus_term(l->c);
	m.leader_id = l->id;
	m.prev_log_idx = last - 1;
	m.prev_log_term = j->log[last - 2].term;
	m.leader_commit = last;
	m.entries = &e;
	m.entry_count = 1;

	rr_status_t st = rr_consensus_recv(j->c, l->id, &m);

	for (int i = 0; i < 20 && st == RR_OK; i++) {
		s->now_us += STEP_US;
		j->synced = j->log_n;
		st = rr_consensus_tick(j->c);
	}

	CHECK(st == RR_ERR_IO);
	CHECK(rr_consensus_tick(j->c) == RR_ERR_IO);

	sim_free(s);

	return mem_clean();
}

/* A lagging follower gets at most one read from the log per tick: new entries do not wait. */
static int test_catch_up_reads_once_per_tick(void)
{
	sim_t *s = &g_sim;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 256, 200) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	node_t *lag = &s->nodes[l->id % NODES];

	lag->down = 1;

	for (int round = 0; round < 10; round++) {
		for (uint8_t t = 1; t <= 10; t++) {
			CHECK(propose_tag(l, (uint8_t) (round * 10 + t)) == 0);
		}

		CHECK(sim_run(s, 200) == 0);
	}

	CHECK(l->applied_n == 101 && lag->applied_n == 1);

	lag->down = 0;

	size_t most = 0;
	size_t pending = 0;
	size_t lookups = 0;

	for (unsigned step = 0; step < 600 && lag->applied_n < l->applied_n; step++) {
		size_t batches = l->reads - l->reads_single;
		size_t singles = l->reads_single;

		CHECK(sim_step(s) == 0);

		size_t taken = l->reads - l->reads_single - batches;

		most = taken > most ? taken : most;
		pending += rr_consensus_pending(l->c) ? 1u : 0u;

		/* Once the follower takes entries, each message starts after the last one read. */
		lookups += lag->log_n > 10 ? l->reads_single - singles : 0u;
	}

	CHECK(most == 1);
	CHECK(pending > 0);
	CHECK(lookups == 0);
	CHECK(same_applied(s, l, lag) == 0);

	sim_free(s);

	return mem_clean();
}

static int test_inflight_limit(void)
{
	sim_t *s = &g_sim;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	node_t *lag = &s->nodes[l->id % NODES];

	s->cut[l->id][lag->id] = 1;
	s->append_tries[lag->id] = 0;

	for (uint8_t t = 1; t <= 30; t++) {
		CHECK(propose_tag(l, t) == 0);
		CHECK(sim_run(s, 5) == 0);
	}

	CHECK(s->append_tries[lag->id] <= 4);

	s->cut[l->id][lag->id] = 0;
	CHECK(sim_run(s, 6000) == 0);
	CHECK(same_applied(s, l, lag) == 0);
	CHECK(lag->applied_n == l->applied_n);

	sim_free(s);

	return mem_clean();
}

/* The limit changes at run time: a cut follower gets no more than the current limit. */
static int test_inflight_limit_changes(void)
{
	sim_t *s = &g_sim;
	const uint32_t limits[] = {9, 2, 6};

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	node_t *lag = &s->nodes[l->id % NODES];

	for (size_t round = 0; round < sizeof(limits) / sizeof(limits[0]); round++) {
		rr_consensus_set_max_inflight(l->c, limits[round]);
		s->cut[l->id][lag->id] = 1;
		s->append_tries[lag->id] = 0;

		for (uint8_t t = 1; t <= 30; t++) {
			CHECK(propose_tag(l, (uint8_t) (round * 30 + t)) == 0);
			CHECK(sim_run(s, 5) == 0);
		}

		CHECK(s->append_tries[lag->id] <= limits[round]);
		CHECK(s->append_tries[lag->id] + 1 >= limits[round]);
		s->cut[l->id][lag->id] = 0;
		CHECK(sim_run(s, 6000) == 0);
		CHECK(same_applied(s, l, lag) == 0);
	}

	sim_free(s);

	return mem_clean();
}

/* Followers that hear the leader in pieces do not start an election. */
static int leader_silent_for(sim_t *s, node_t *l, int alive)
{
	uint64_t terms[NODES + 1];

	for (int32_t id = 1; id <= NODES; id++) {
		terms[id] = rr_consensus_term(s->nodes[id - 1].c);
	}

	for (int i = 0; i < 50; i++) {
		CHECK(sim_run(s, 100) == 0);

		for (int32_t id = 1; id <= NODES; id++) {
			if (alive && id != l->id) {
				rr_consensus_leader_alive(s->nodes[id - 1].c, l->id);
			}
		}
	}

	for (int32_t id = 1; id <= NODES; id++) {
		if (id != l->id && (rr_consensus_term(s->nodes[id - 1].c) != terms[id]) == alive) {
			return 1;
		}
	}

	return 0;
}

static int test_leader_alive_holds_off_election(void)
{
	for (int alive = 0; alive <= 1; alive++) {
		sim_t *s = &g_sim;

		memset(s, 0, sizeof(*s));

		for (int32_t id = 1; id <= NODES; id++) {
			CHECK(node_start(s, id, 0, 0) == 0);
		}

		CHECK(sim_run(s, 10000) == 0);

		node_t *l = leader_of(s);

		CHECK(l != NULL);

		for (int32_t id = 1; id <= NODES; id++) {
			s->cut[l->id][id] = 1;
		}

		CHECK(leader_silent_for(s, l, alive) == 0);
		sim_free(s);
		CHECK(mem_clean() == 0);
	}

	return 0;
}

/* A follower with a slow writer takes the entries, but answers and applies only after the sync. */
static int test_follower_replies_after_sync(void)
{
	sim_t *s = &g_sim;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	node_t *slow = &s->nodes[l->id % NODES];
	int32_t slowest = 0;

	CHECK(sim_run(s, 500) == 0);

	uint64_t synced_before = slow->synced;
	size_t applied_before = slow->applied_n;
	size_t waits_before = slow->waits;

	slow->hold_sync = 1;

	for (uint8_t t = 1; t <= 5; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 1000) == 0);

	/* The slow follower has the entries in its log and did not wait for the sync. */
	CHECK(slow->log_n > synced_before);
	CHECK(slow->waits == waits_before);
	CHECK(slow->synced == synced_before);
	CHECK(slow->applied_n == applied_before);

	/* The leader committed with the other follower, and has no ack from the slow one. */
	CHECK(l->applied_n > applied_before);
	CHECK(rr_consensus_peer_floor(l->c, &slowest) <= synced_before);
	CHECK(slowest == slow->id);

	slow->hold_sync = 0;
	CHECK(sim_run(s, 1000) == 0);
	CHECK(slow->synced == slow->log_n);
	CHECK(rr_consensus_peer_floor(l->c, &slowest) >= slow->log_n);
	CHECK(same_applied(s, l, slow) == 0);

	sim_free(s);

	return mem_clean();
}

static int has_event(const node_t *n, int added, int32_t id, uint16_t port, const char *host)
{
	for (size_t i = 0; i < n->ev_n; i++) {
		if (n->ev[i].added == added && n->ev[i].id == id && n->ev[i].port == port &&
		    strcmp(n->ev[i].host, host) == 0) {
			return 1;
		}
	}

	return 0;
}

/* The voting flag of a member in the table of a node, or -1 when it is not a member. */
static int voting_in_table(const node_t *n, int32_t id, size_t *count)
{
	rr_consensus_member_t tab[RR_CONSENSUS_MEMBERS_MAX];
	size_t total = rr_consensus_members(n->c, tab, RR_CONSENSUS_MEMBERS_MAX);

	*count = total;

	for (size_t i = 0; i < total; i++) {
		if (tab[i].id == id) {
			return tab[i].voting;
		}
	}

	return -1;
}

/* The read-only flag of a member in the table of a node, or -1 when it is not a member. */
static int read_only_in_table(const node_t *n, int32_t id)
{
	rr_consensus_member_t tab[RR_CONSENSUS_MEMBERS_MAX];
	size_t total = rr_consensus_members(n->c, tab, RR_CONSENSUS_MEMBERS_MAX);

	for (size_t i = 0; i < total; i++) {
		if (tab[i].id == id) {
			return tab[i].read_only;
		}
	}

	return -1;
}

/* A node joins read-only, catches up, is promoted (which clears the flag), and a founder goes. */
static int test_membership(void)
{
	sim_t *s = &g_sim;
	size_t n_members = 0;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	for (uint8_t t = 1; t <= 5; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 500) == 0);

	/* A snapshot index on the leader must not change what a joiner is sent from index 1. */
	CHECK(rr_consensus_set_snapshot(l->c, l->applied[l->applied_n - 1].index,
	                                rr_consensus_term(l->c)) == RR_OK);
	CHECK(node_start_joiner(s, 4) == 0);

	node_t *j = node_by_id(s, 4);
	node_t *f = &s->nodes[l->id % NODES];

	/* Nobody knows the joiner yet, and it does not start an election: it has no vote. */
	CHECK(sim_run(s, 3000) == 0);
	CHECK(!rr_consensus_is_leader(j->c) && rr_consensus_term(j->c) == 0 && j->log_n == 0);

	CHECK(rr_consensus_member_add(f->c, 4, "n4.example", 7443, false, 0) == RR_ERR_DENIED);
	CHECK(rr_consensus_member_promote(l->c, 4, 0) == RR_ERR_NOT_FOUND);
	CHECK(rr_consensus_member_add(l->c, 1, "x", 1, false, 0) == RR_ERR_EXISTS);
	CHECK(rr_consensus_member_add(l->c, 4, "bad host", 7443, false, 0) == RR_ERR_INVALID);

	/* The longest host is the DNS limit: one byte more is refused. */
	char n4[RR_NODE_HOST_MAX + 2];

	memset(n4, 'n', sizeof(n4) - 1u);
	n4[sizeof(n4) - 1u] = '\0';
	CHECK(rr_consensus_member_add(l->c, 4, n4, 7443, false, 0) == RR_ERR_INVALID);
	n4[RR_NODE_HOST_MAX] = '\0';
	CHECK(rr_consensus_member_add(l->c, 4, n4, 7443, true, 0) == RR_OK);
	CHECK(rr_consensus_member_add(l->c, 4, n4, 7443, false, 0) == RR_ERR_EXISTS);
	CHECK(rr_consensus_member_promote(l->c, 4, 0) == RR_ERR_INVALID);

	/* The node catches up from the start of the log. */
	CHECK(sim_run(s, 3000) == 0);
	CHECK(j->log_n == l->log_n && same_applied(s, l, j) == 0);
	CHECK(rr_consensus_member_caught_up(l->c, 4));
	CHECK(has_event(l, 1, 4, 7443, n4) && has_event(f, 1, 4, 7443, n4));
	CHECK(voting_in_table(l, 4, &n_members) == 0 && n_members == 4);
	CHECK(voting_in_table(j, 4, &n_members) == 0);
	CHECK(read_only_in_table(l, 4) == 1 && read_only_in_table(f, 4) == 1 &&
	      read_only_in_table(j, 4) == 1);

	/* Promotion makes it a voter in every table and clears the flag. */
	CHECK(rr_consensus_member_promote(l->c, 4, 0) == RR_OK);
	CHECK(sim_run(s, 2000) == 0);
	CHECK(voting_in_table(l, 4, &n_members) == 1 && voting_in_table(j, 4, &n_members) == 1);
	CHECK(read_only_in_table(l, 4) == 0 && read_only_in_table(f, 4) == 0 &&
	      read_only_in_table(j, 4) == 0);

	for (uint8_t t = 10; t <= 12; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 1000) == 0);
	CHECK(same_applied(s, l, j) == 0 && same_applied(s, l, f) == 0);

	/* A founder is removed. The leader cannot remove itself. */
	node_t *gone = &s->nodes[(l->id + 1) % NODES];
	node_t *third = &s->nodes[l->id % NODES];

	CHECK(gone->id != l->id && gone->id != 4);
	CHECK(rr_consensus_member_remove(l->c, l->id, 0) == RR_ERR_DENIED);
	CHECK(rr_consensus_member_remove(l->c, 9, 0) == RR_ERR_NOT_FOUND);
	CHECK(rr_consensus_member_remove(l->c, gone->id, 0) == RR_OK);
	CHECK(sim_run(s, 2000) == 0);
	CHECK(voting_in_table(l, gone->id, &n_members) == -1 && n_members == 3);
	CHECK(has_event(l, 0, gone->id, 0, ""));

	size_t gone_applied = gone->applied_n;

	for (uint8_t t = 20; t <= 22; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 1500) == 0);
	CHECK(same_applied(s, l, j) == 0 && same_applied(s, l, third) == 0);
	CHECK(gone->applied_n == gone_applied && l->applied_n > gone_applied);

	sim_free(s);

	return mem_clean();
}

/* A node that is not electable never campaigns, but it still votes and follows a leader. */
static int test_not_electable(void)
{
	sim_t *s = &g_sim;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(rr_consensus_set_electable(NULL, false) == RR_ERR_INVALID);
	CHECK(rr_consensus_set_electable(s->nodes[0].c, false) == RR_OK);
	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL && l->id != 1);
	CHECK(rr_consensus_term(s->nodes[0].c) == rr_consensus_term(l->c));
	CHECK(propose_tag(l, 1) == 0 && sim_run(s, 2000) == 0);
	CHECK(tag_applied(&s->nodes[0], 1));

	/* The leader goes down: the other electable node wins with the vote of node 1. */
	node_t *m = &s->nodes[l->id == 2 ? 2 : 1];
	uint64_t term = rr_consensus_term(l->c);

	l->down = 1;
	CHECK(sim_run(s, 10000) == 0);
	CHECK(leader_of(s) == m && rr_consensus_term(m->c) > term);
	CHECK(!rr_consensus_is_leader(s->nodes[0].c));

	/* The old leader returns and cannot campaign either: with the new leader down, none appears. */
	l->down = 0;
	CHECK(sim_run(s, 3000) == 0);
	CHECK(rr_consensus_set_electable(l->c, false) == RR_OK);
	m->down = 1;
	CHECK(sim_run(s, 10000) == 0);
	CHECK(leader_of(s) == NULL);

	CHECK(rr_consensus_set_electable(l->c, true) == RR_OK);
	CHECK(sim_run(s, 10000) == 0);
	CHECK(leader_of(s) == l);

	sim_free(s);

	return mem_clean();
}

/* A member without a vote never campaigns, even when no voter does and all would vote for it. */
static int test_learner_never_leads(void)
{
	sim_t *s = &g_sim;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);
	CHECK(node_start_joiner(s, 4) == 0);
	CHECK(rr_consensus_member_add(l->c, 4, "n4.example", 7443, true, 0) == RR_OK);
	CHECK(sim_run(s, 3000) == 0);

	node_t *j = node_by_id(s, 4);
	node_t *a = &s->nodes[l->id % NODES];
	node_t *b = &s->nodes[(l->id + 1) % NODES];
	uint64_t term = rr_consensus_term(l->c);

	CHECK(same_applied(s, l, j) == 0);
	CHECK(rr_consensus_set_electable(a->c, false) == RR_OK);
	CHECK(rr_consensus_set_electable(b->c, false) == RR_OK);
	l->down = 1;
	CHECK(sim_run(s, 10000) == 0);
	CHECK(leader_of(s) == NULL && rr_consensus_term(j->c) == term);

	/* The voters can still elect one of their own. */
	CHECK(rr_consensus_set_electable(a->c, true) == RR_OK);
	CHECK(sim_run(s, 10000) == 0);
	CHECK(leader_of(s) == a && rr_consensus_leader_id(j->c) == a->id);

	sim_free(s);

	return mem_clean();
}

/* A node with the apply off keeps taking entries with no failure, and catches up when it is on. */
static int test_apply_disabled(void)
{
	sim_t *s = &g_sim;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(rr_consensus_set_apply_enabled(NULL, false) == RR_ERR_INVALID);
	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	node_t *f = &s->nodes[l->id == 1 ? 1 : 0];

	CHECK(rr_consensus_apply_enabled(f->c));

	/* The follower switches its apply off from inside the callback, after tag 5. */
	f->stop_tag = 5;

	for (uint8_t t = 1; t <= 10; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 3000) == 0);
	CHECK(tag_applied(l, 10));
	CHECK(tag_applied(f, 5) && !tag_applied(f, 6) && !rr_consensus_apply_enabled(f->c));

	/* The log keeps growing on the follower, and it still follows the leader. */
	CHECK(propose_tag(l, 11) == 0 && sim_run(s, 2000) == 0);
	CHECK(!tag_applied(f, 6) && tag_applied(l, 11));
	CHECK(rr_consensus_leader_id(f->c) == l->id);

	/* Switched on again: it applies the rest, in order. */
	f->stop_tag = 0;
	CHECK(rr_consensus_set_apply_enabled(f->c, true) == RR_OK && rr_consensus_apply_enabled(f->c));
	CHECK(sim_run(s, 2000) == 0);
	CHECK(same_applied(s, l, f) == 0 && tag_applied(f, 11));

	sim_free(s);

	return mem_clean();
}

static int start_three(sim_t *s, node_t **leader)
{
	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);
	*leader = leader_of(s);
	CHECK(*leader != NULL);

	return 0;
}

/*
 * A message from a leader of a later term that disagrees with follower f on its last entry: at the
 * previous entry (at_prev) or in the entries sent. e must live as long as m.
 */
static void conflict_msg(const node_t *l, const node_t *f, bool at_prev, rr_consensus_msg_t *out,
                         rr_consensus_entry_t *e_out)
{
	rr_consensus_entry_t e;
	rr_consensus_msg_t m;
	size_t k = f->log_n;

	memset(&e, 0, sizeof(e));
	memset(&m, 0, sizeof(m));
	m.type = RR_CONSENSUS_APPEND_REQ;
	m.term = rr_consensus_term(l->c) + 1;
	m.leader_id = l->id;
	m.leader_commit = k;

	if (at_prev) {
		m.prev_log_idx = k;
		m.prev_log_term = f->log[k - 1].term + 1;
	} else {
		e.term = m.term;
		e.kind = f->log[k - 1].kind;
		e.payload = f->log[k - 1].data;
		e.payload_len = f->log[k - 1].len;
		m.prev_log_idx = k - 1;
		m.prev_log_term = f->log[k - 2].term;
		m.entry_count = 1;
	}

	*e_out = e;
	*out = m;
	out->entries = m.entry_count > 0 ? e_out : NULL;
}

/* conflict_msg on an entry that f holds as committed: the group fails for good. */
static int send_conflict(const node_t *l, node_t *f, bool at_prev)
{
	rr_consensus_entry_t e;
	rr_consensus_msg_t m;

	CHECK(f->log_n >= 2 && rr_consensus_commit_index(f->c) >= f->log_n);
	conflict_msg(l, f, at_prev, &m, &e);
	CHECK(rr_consensus_recv(f->c, l->id, &m) == RR_ERR_CORRUPT);
	CHECK(rr_consensus_tick(f->c) == RR_ERR_IO);
	CHECK(rr_consensus_recv(f->c, l->id, &m) == RR_ERR_IO);
	return 0;
}

static int test_committed_conflict(void)
{
	sim_t *s = &g_sim;
	node_t *l = NULL;

	CHECK(start_three(s, &l) == 0);

	for (uint8_t t = 1; t <= 3; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 2000) == 0);

	node_t *a = node_by_id(s, l->id == 1 ? 2 : 1);
	node_t *b = node_by_id(s, l->id == 3 ? 2 : 3);

	CHECK(send_conflict(l, a, true) == 0);
	CHECK(send_conflict(l, b, false) == 0);

	sim_free(s);

	return mem_clean();
}

/*
 * Voter id starts again as after a crash: its log and term are kept, its applied index is 0, so
 * its commit index starts at 0. floor is the committed floor of its synced mark.
 */
static int node_restart_crashed(sim_t *s, int32_t id, uint64_t floor)
{
	node_t *n = node_by_id(s, id);
	int32_t peers[NODES - 1];
	size_t pc = 0;
	rr_consensus_config_t cfg = {0};

	rr_consensus_destroy(n->c);
	n->c = NULL;
	n->applied_n = 0;

	for (int32_t p = 1; p <= NODES; p++) {
		if (p != id && pc < NODES - 1) {
			peers[pc++] = p;
		}
	}

	cfg.node_id = id;
	cfg.term = n->term;
	cfg.vote = n->vote;
	cfg.committed_floor = floor;
	cfg.peers = peers;
	cfg.peer_count = pc;
	cfg.ops.write = op_write;
	cfg.ops.wait_synced = op_wait_synced;
	cfg.ops.synced_index = op_synced_index;
	cfg.ops.apply = op_apply;
	cfg.ops.persist = op_persist;
	cfg.ops.monotonic_us = op_clock;
	cfg.ops.truncate = op_truncate;
	cfg.ops.read = op_read;
	cfg.ops.send = op_send;
	cfg.ops.member_event = op_member_event;
	cfg.ops.ctx = n;
	CHECK(rr_consensus_create(&cfg, &n->c) == RR_OK);

	for (size_t i = 0; i < n->log_n; i++) {
		rr_consensus_entry_t e = {.index = i + 1,
		                          .term = n->log[i].term,
		                          .kind = n->log[i].kind,
		                          .payload = n->log[i].data,
		                          .payload_len = n->log[i].len};

		CHECK(rr_consensus_load(n->c, &e) == RR_OK);
	}

	CHECK(rr_consensus_start(n->c) == RR_OK);
	CHECK(rr_consensus_commit_index(n->c) == 0);
	return 0;
}

/*
 * After a crash the commit index starts at the checkpoint (0 here). An entry at or below the
 * committed floor is still refused as committed; one above it is replaced as before.
 */
static int test_committed_floor(void)
{
	sim_t *s = &g_sim;
	node_t *l = NULL;
	rr_consensus_entry_t e;
	rr_consensus_msg_t m;

	CHECK(start_three(s, &l) == 0);

	for (uint8_t t = 1; t <= 3; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 2000) == 0);

	node_t *a = node_by_id(s, l->id == 1 ? 2 : 1);
	node_t *b = node_by_id(s, l->id == 3 ? 2 : 3);
	size_t k = a->log_n;

	CHECK(k >= 2 && b->log_n == k);

	/* At the floor: refused, in the entries and at the previous entry. */
	CHECK(node_restart_crashed(s, a->id, k) == 0);
	conflict_msg(l, a, false, &m, &e);
	CHECK(rr_consensus_recv(a->c, l->id, &m) == RR_ERR_CORRUPT && a->log_n == k);
	CHECK(node_restart_crashed(s, a->id, k) == 0);
	conflict_msg(l, a, true, &m, &e);
	CHECK(rr_consensus_recv(a->c, l->id, &m) == RR_ERR_CORRUPT && a->log_n == k);

	/* Below it: the last entry is not known as committed and is replaced. */
	CHECK(node_restart_crashed(s, b->id, k - 1) == 0);
	conflict_msg(l, b, false, &m, &e);

	size_t cut = b->truncates;

	CHECK(rr_consensus_recv(b->c, l->id, &m) == RR_OK);
	CHECK(b->truncates == cut + 1 && b->log_n == k && b->log[k - 1].term == m.term);

	sim_free(s);

	return mem_clean();
}

/* Candidate from asks f for its vote in term. *granted is the answer that f sends. */
static int ask_vote(node_t *f, int32_t from, bool prevote, uint64_t term, uint64_t last_idx,
                    int *granted)
{
	sim_t *s = f->sim;
	rr_consensus_msg_t m;

	for (size_t i = 0; i < MAX_MSGS; i++) {
		if (s->msgs[i].used) {
			msg_free(&s->msgs[i]);
		}
	}

	memset(&m, 0, sizeof(m));
	m.type = RR_CONSENSUS_VOTE_REQ;
	m.term = term;
	m.prevote = prevote ? 1 : 0;
	m.candidate_id = from;
	m.last_log_idx = last_idx;
	m.last_log_term = f->log[last_idx - 1].term;
	*granted = -1;
	CHECK(rr_consensus_recv(f->c, from, &m) == RR_OK);

	for (size_t i = 0; i < MAX_MSGS; i++) {
		if (s->msgs[i].used && s->msgs[i].from == f->id &&
		    s->msgs[i].m.type == RR_CONSENSUS_VOTE_RESP) {
			*granted = s->msgs[i].m.vote_granted;
		}
	}

	CHECK(*granted >= 0);
	return 0;
}

/*
 * The removal of a conflicting tail leaves a voter with no entry in memory. While its last entry
 * cannot be read, it knows no term to compare a candidate with: it gives no vote and no prevote.
 */
static int vote_with_unread_tail(rr_status_t fail)
{
	sim_t *s = &g_sim;
	node_t *l = NULL;
	rr_consensus_entry_t e;
	rr_consensus_msg_t m;
	int granted = 0;

	CHECK(start_three(s, &l) == 0);

	for (uint8_t t = 1; t <= 3; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 2000) == 0);

	node_t *f = node_by_id(s, l->id == 1 ? 2 : 1);
	int32_t other = 6 - l->id - f->id;
	size_t k = f->log_n;

	CHECK(k >= 4 && f->applied_n == k && rr_consensus_commit_index(f->c) == k);

	/* An entry that is never committed, then a later leader that has another one in its place. */
	conflict_msg(l, f, false, &m, &e);
	m.term--;
	e.term--;
	m.prev_log_idx = k;
	m.prev_log_term = f->log[k - 1].term;
	CHECK(rr_consensus_recv(f->c, l->id, &m) == RR_OK && f->log_n == k + 1);

	/* The tick lets the applied entries go from memory: only the last one stays. */
	f->synced = f->log_n;
	CHECK(rr_consensus_tick(f->c) == RR_OK);
	conflict_msg(l, f, true, &m, &e);
	CHECK(rr_consensus_recv(f->c, l->id, &m) == RR_OK && f->log_n == k);

	uint64_t term = m.term + 1;

	/* The candidate lacks committed entries. */
	f->read_fail = fail;
	CHECK(ask_vote(f, other, false, term, 1, &granted) == 0);
	CHECK(f->failed_reads > 0);
	CHECK(granted == 0 && f->vote != other);
	CHECK(ask_vote(f, other, true, term + 1, 1, &granted) == 0);
	CHECK(granted == 0);

	/* Nor does it trust one that has them all: it cannot tell. */
	CHECK(ask_vote(f, other, false, term, k, &granted) == 0);
	CHECK(granted == 0 && f->vote != other);

	/* The read works again: the same term still has its vote to give. */
	f->read_fail = RR_OK;
	CHECK(ask_vote(f, other, false, term, 1, &granted) == 0);
	CHECK(granted == 0 && f->vote != other);
	CHECK(ask_vote(f, other, false, term, k, &granted) == 0);
	CHECK(granted == 1 && f->vote == other);

	sim_free(s);

	return mem_clean();
}

static int test_no_vote_with_an_unread_tail(void)
{
	CHECK(vote_with_unread_tail(RR_ERR_IO) == 0);
	CHECK(vote_with_unread_tail(RR_ERR_NOMEM) == 0);

	return 0;
}

static int test_transfer_to_voter(void)
{
	sim_t *s = &g_sim;
	node_t *l = NULL;

	CHECK(start_three(s, &l) == 0);
	CHECK(propose_tag(l, 1) == 0 && sim_run(s, 1000) == 0);

	node_t *t = &s->nodes[l->id % NODES];
	node_t *other = &s->nodes[(l->id + 1) % NODES];
	uint64_t term = rr_consensus_term(l->c);
	uint8_t tag = 2;
	uint64_t index = 0;

	CHECK(rr_consensus_member_match(l->c, t->id) == (uint64_t) l->log_n);
	CHECK(rr_consensus_member_match(l->c, l->id) == 0);
	CHECK(rr_consensus_member_match(t->c, l->id) == 0);
	CHECK(rr_consensus_transfer_leader(t->c, other->id) == RR_ERR_DENIED);
	CHECK(rr_consensus_transfer_leader(l->c, l->id) == RR_ERR_EXISTS);
	CHECK(rr_consensus_transfer_leader(l->c, 9) == RR_ERR_NOT_FOUND);
	CHECK(rr_consensus_transfer_leader(l->c, -1) == RR_ERR_NOT_FOUND);
	CHECK(rr_consensus_transfer_target(l->c) == -1);

	CHECK(rr_consensus_transfer_leader(l->c, t->id) == RR_OK);
	CHECK(rr_consensus_transfer_target(l->c) == t->id);
	CHECK(rr_consensus_transfer_leader(l->c, other->id) == RR_ERR_TIMEOUT);
	CHECK(rr_consensus_propose(l->c, RR_TXLOG_COMMIT, PAYLOAD, fill_tag, &tag, &index) ==
	      RR_ERR_TIMEOUT);

	CHECK(sim_run(s, 500) == 0);
	CHECK(leader_of(s) == t && rr_consensus_term(t->c) > term);
	CHECK(!rr_consensus_is_leader(l->c) && rr_consensus_leader_id(l->c) == t->id);
	CHECK(rr_consensus_transfer_target(l->c) == -1);
	CHECK(propose_tag(t, 3) == 0 && sim_run(s, 1000) == 0);

	for (int i = 0; i < NODES; i++) {
		CHECK(tag_applied(&s->nodes[i], 3) && same_applied(s, t, &s->nodes[i]) == 0);
	}

	sim_free(s);

	return mem_clean();
}

static int test_transfer_refuses_learner(void)
{
	sim_t *s = &g_sim;
	node_t *l = NULL;

	CHECK(start_three(s, &l) == 0);
	CHECK(node_start_joiner(s, 4) == 0);
	CHECK(rr_consensus_member_add(l->c, 4, "n4.example", 7443, false, 0) == RR_OK);
	CHECK(sim_run(s, 2000) == 0);
	CHECK(rr_consensus_member_match(l->c, 4) == (uint64_t) l->log_n);
	CHECK(rr_consensus_transfer_leader(l->c, 4) == RR_ERR_INVALID);
	CHECK(rr_consensus_transfer_target(l->c) == -1);
	CHECK(propose_tag(l, 1) == 0 && sim_run(s, 1000) == 0);
	CHECK(leader_of(s) == l && tag_applied(node_by_id(s, 4), 1));

	sim_free(s);

	return mem_clean();
}

static int test_transfer_times_out(void)
{
	sim_t *s = &g_sim;
	node_t *l = NULL;

	CHECK(start_three(s, &l) == 0);

	node_t *t = &s->nodes[l->id % NODES];
	uint64_t term = rr_consensus_term(l->c);

	t->down = 1;
	CHECK(rr_consensus_transfer_leader(l->c, t->id) == RR_OK);
	CHECK(sim_run(s, 2000) == 0);
	CHECK(rr_consensus_transfer_target(l->c) == -1);
	CHECK(leader_of(s) == l && rr_consensus_term(l->c) == term);
	CHECK(propose_tag(l, 1) == 0 && sim_run(s, 1000) == 0 && tag_applied(l, 1));

	t->down = 0;
	CHECK(sim_run(s, 2000) == 0 && tag_applied(t, 1));

	sim_free(s);

	return mem_clean();
}

/* Only the leader of the current term may start an election on another node. */
static int test_timeout_now_from_follower_dropped(void)
{
	sim_t *s = &g_sim;
	node_t *l = NULL;

	CHECK(start_three(s, &l) == 0);

	node_t *a = &s->nodes[l->id % NODES];
	node_t *b = &s->nodes[(l->id + 1) % NODES];
	uint64_t term = rr_consensus_term(a->c);
	rr_consensus_msg_t m;

	memset(&m, 0, sizeof(m));
	m.type = RR_CONSENSUS_TIMEOUT_NOW;
	m.term = term;
	m.leader_id = b->id;
	CHECK(rr_consensus_recv(a->c, b->id, &m) == RR_OK);
	m.leader_id = l->id;
	CHECK(rr_consensus_recv(a->c, b->id, &m) == RR_OK);
	m.term = term - 1;
	CHECK(rr_consensus_recv(a->c, l->id, &m) == RR_OK);
	CHECK(rr_consensus_term(a->c) == term && rr_consensus_leader_id(a->c) == l->id);
	CHECK(sim_run(s, 500) == 0 && leader_of(s) == l);

	sim_free(s);

	return mem_clean();
}

/*
 * A follower is down while node 4 joins and takes the lead. Back, it refuses node 4 until node 4
 * is admitted; then the CONFIG entries make node 4 a voter in its table and it catches up.
 */
static int test_admit_unknown_leader(void)
{
	sim_t *s = &g_sim;
	node_t *l = NULL;
	size_t members = 0;

	CHECK(start_three(s, &l) == 0);
	CHECK(propose_tag(l, 1) == 0 && sim_run(s, 1000) == 0);

	node_t *lag = &s->nodes[l->id % NODES];

	lag->down = 1;
	CHECK(node_start_joiner(s, 4) == 0);
	CHECK(rr_consensus_member_add(l->c, 4, "n4.example", 7443, false, 0) == RR_OK);
	CHECK(sim_run(s, 4000) == 0);
	CHECK(rr_consensus_member_promote(l->c, 4, 0) == RR_OK);
	CHECK(sim_run(s, 2000) == 0);
	CHECK(rr_consensus_transfer_leader(l->c, 4) == RR_OK && sim_run(s, 500) == 0);

	node_t *j = node_by_id(s, 4);

	CHECK(leader_of(s) == j && propose_tag(j, 2) == 0);
	lag->down = 0;
	CHECK(sim_run(s, 3000) == 0);
	CHECK(!tag_applied(lag, 2) && !rr_consensus_member_known(lag->c, 4));

	CHECK(rr_consensus_member_admit(lag->c, -1) == RR_ERR_INVALID);
	CHECK(rr_consensus_member_admit(lag->c, l->id) == RR_ERR_EXISTS);
	CHECK(rr_consensus_member_admit(lag->c, 4) == RR_OK);
	CHECK(rr_consensus_member_known(lag->c, 4));
	CHECK(rr_consensus_member_admit(lag->c, 4) == RR_ERR_EXISTS);

	CHECK(sim_run(s, 3000) == 0);
	CHECK(tag_applied(lag, 2) && voting_in_table(lag, 4, &members) == 1 && members == 4);
	CHECK(propose_tag(j, 3) == 0 && sim_run(s, 1000) == 0);
	CHECK(tag_applied(lag, 3) && same_applied(s, j, lag) == 0 && leader_of(s) == j);

	sim_free(s);

	return mem_clean();
}

/*
 * A follower lost messages, and the leader goes back to the entry after its match index. The entry
 * before that one is only on disk. When its read fails once (fail), the follower stays healthy and
 * catches up later, as it does when the read works.
 */
static int prev_entry_read(bool fail)
{
	sim_t *s = &g_sim;
	node_t *l = NULL;

	CHECK(start_three(s, &l) == 0);

	for (uint8_t t = 1; t <= 3; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 2000) == 0);

	node_t *f = &s->nodes[l->id % NODES];
	uint64_t match = f->log_n;

	CHECK(l->log_n == match && rr_consensus_commit_index(f->c) == match);

	/* The link drops for less than an election timeout. */
	s->cut[l->id][f->id] = 1;

	for (uint8_t t = 4; t <= 6; t++) {
		CHECK(propose_tag(l, t) == 0 && sim_run(s, 50) == 0);
	}

	CHECK(sim_run(s, 100) == 0);
	CHECK(l->applied_n == match + 3 && f->log_n == match && leader_of(s) == l);

	size_t single = l->reads_single;

	l->io_once_at = fail ? match : 0;
	s->cut[l->id][f->id] = 0;

	int ran = sim_run(s, 3000);

	/* The leader did read that entry. */
	CHECK(l->io_once_at == 0 && (fail || l->reads_single > single));
	CHECK(s->no_prev_term == 0);
	CHECK(ran == 0);
	CHECK(leader_of(s) == l && tag_applied(f, 6) && same_applied(s, l, f) == 0);

	sim_free(s);

	return mem_clean();
}

static int test_failed_read_of_the_previous_entry(void)
{
	CHECK(prev_entry_read(false) == 0);
	CHECK(prev_entry_read(true) == 0);

	return 0;
}

/* The answers to AppendEntries that wait in the network, by what they say. */
static size_t replies_queued(const sim_t *s, int32_t from, int32_t to, uint8_t success,
                             uint64_t current_idx)
{
	size_t n = 0;

	for (size_t i = 0; i < MAX_MSGS; i++) {
		const net_msg_t *q = &s->msgs[i];

		if (q->used && q->from == from && q->to == to && q->m.type == RR_CONSENSUS_APPEND_RESP &&
		    q->m.success == success && q->m.current_idx == current_idx) {
			n++;
		}
	}

	return n;
}

/*
 * The leader sends a follower entries that it holds already. The log of the follower stays as it
 * is, also when the follower cannot read one of them back.
 */
static int test_resent_entries_with_a_failed_read(void)
{
	sim_t *s = &g_sim;
	node_t *l = NULL;
	rr_consensus_entry_t e[3];
	rr_consensus_msg_t m;

	CHECK(start_three(s, &l) == 0);

	for (uint8_t t = 1; t <= 4; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 2000) == 0);

	node_t *f = &s->nodes[l->id % NODES];
	size_t held = f->log_n;

	CHECK(held > 4 && held == l->log_n && same_applied(s, l, f) == 0);
	CHECK(f->log[held - 4].tag == 1 && f->log[held - 1].tag == 4);
	memset(e, 0, sizeof(e));
	memset(&m, 0, sizeof(m));

	for (size_t i = 0; i < 3; i++) {
		const log_entry_t *from = &l->log[held - 3 + i];

		e[i].index = held - 2 + i;
		e[i].term = from->term;
		e[i].kind = from->kind;
		e[i].payload = from->data;
		e[i].payload_len = from->len;
	}

	m.type = RR_CONSENSUS_APPEND_REQ;
	m.term = rr_consensus_term(l->c);
	m.leader_id = l->id;
	m.msg_id = 1;
	m.prev_log_idx = held - 3;
	m.prev_log_term = l->log[held - 4].term;
	m.leader_commit = held;
	m.entries = e;
	m.entry_count = 3;

	/* Every read works: the entries are found and nothing is added. */
	CHECK(rr_consensus_recv(f->c, l->id, &m) == RR_OK);
	CHECK(f->log_n == held);

	CHECK(replies_queued(s, f->id, l->id, 1, held) == 1);

	/* The follower refuses the message and names its last entry. Its group goes on. */
	f->nomem_at = held - 2;

	rr_status_t st = rr_consensus_recv(f->c, l->id, &m);

	f->nomem_at = 0;
	CHECK(f->failed_reads > 0);

	if (f->log_n != held) {
		fprintf(stderr, "the log held %zu entries and holds %zu, recv status %d, tags", held,
		        f->log_n, (int) st);

		for (size_t i = 0; i < f->log_n; i++) {
			fprintf(stderr, " %u", (unsigned) f->log[i].tag);
		}

		fputc('\n', stderr);
	}

	CHECK(f->log_n == held);
	CHECK(st == RR_OK && replies_queued(s, f->id, l->id, 0, held) == 1);
	CHECK(propose_tag(l, 5) == 0 && sim_run(s, 2000) == 0);
	CHECK(leader_of(s) == l && f->log_n == held + 1 && same_applied(s, l, f) == 0);
	sim_free(s);

	return mem_clean();
}

static size_t g_read_warns;

/* Counts the lines about a failed read of the log, and keeps them off stderr. */
static void count_read_warns(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	static const char needle[] = "a read of the log from index";
	size_t k = sizeof(needle) - 1;

	RR_UNUSED(ctx);

	for (size_t i = 0; level == RR_LOG_WARN && i + k <= len; i++) {
		if (memcmp(line + i, needle, k) == 0) {
			g_read_warns++;

			return;
		}
	}

	rr_log_stderr_sink(NULL, level, line, len);
}

/*
 * The log files below the entry that a follower needs next are deleted, and the leader has not been
 * told the new log floor yet. It sends nothing with a term that it could not read. Once it knows
 * the floor, it sends a snapshot.
 */
static int test_deleted_previous_entry_waits_for_the_floor(void)
{
	sim_t *s = &g_sim;

	memset(s, 0, sizeof(*s));

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 256, 200) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	node_t *lag = &s->nodes[l->id % NODES];

	lag->down = 1;

	for (uint8_t t = 1; t <= 40; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 1000) == 0);

	uint64_t x = l->applied[l->applied_n - 1].index;
	uint64_t term = rr_consensus_term(l->c);
	uint64_t next = lag->log_n + 1;

	CHECK(rr_consensus_set_snapshot(l->c, x, term) == RR_OK);
	l->gone_below = next;
	lag->down = 0;
	CHECK(sim_run(s, 3000) == 0);

	/* One read per tick at most, and one per answer of the follower. */
	CHECK(l->gone_reads > 0 && l->gone_reads <= 2 * 300);
	CHECK(s->no_prev_term == 0 && l->snap_calls[lag->id] == 0);
	CHECK(lag->log_n == next - 1 && leader_of(s) == l);
	CHECK(rr_consensus_term(l->c) == term && rr_consensus_term(lag->c) == term);

	rr_consensus_set_log_floor(l->c, next);
	CHECK(sim_run(s, 1000) == 0);
	CHECK(l->snap_calls[lag->id] > 0 && l->snap_index == x && s->no_prev_term == 0);

	sim_free(s);

	return mem_clean();
}

/*
 * The read of the entry before the one that a follower needs next keeps failing on the leader. That
 * follower gets no entries, nobody is declared corrupt and nobody starts a new term. The leader
 * tries the read once per tick and logs it once per second.
 */
static int test_read_of_the_previous_entry_keeps_failing(void)
{
	sim_t *s = &g_sim;
	node_t *l = NULL;

	CHECK(start_three(s, &l) == 0);

	for (uint8_t t = 1; t <= 3; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 2000) == 0);

	node_t *f = &s->nodes[l->id % NODES];
	node_t *o = &s->nodes[f->id % NODES];
	uint64_t match = f->log_n;
	uint64_t term = rr_consensus_term(l->c);

	CHECK(o != l && l->log_n == match && rr_consensus_commit_index(f->c) == match);
	s->cut[l->id][f->id] = 1;

	for (uint8_t t = 4; t <= 6; t++) {
		CHECK(propose_tag(l, t) == 0 && sim_run(s, 50) == 0);
	}

	CHECK(sim_run(s, 100) == 0);
	CHECK(l->applied_n == match + 3 && f->log_n == match && leader_of(s) == l);

	g_read_warns = 0;
	rr_log_set_sink(count_read_warns, NULL);
	l->nomem_at = match;
	s->cut[l->id][f->id] = 0;

	/* Three election timeouts. */
	int ran = sim_run(s, 3000);

	rr_log_set_sink(NULL, NULL);
	CHECK(ran == 0);
	CHECK(l->failed_reads > 0 && l->failed_reads <= 2 * 300);
	CHECK(g_read_warns >= 1 && g_read_warns <= 4);
	CHECK(s->no_prev_term == 0 && f->log_n == match && leader_of(s) == l);
	CHECK(same_applied(s, l, o) == 0);

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(rr_consensus_term(s->nodes[id - 1].c) == term);
	}

	l->nomem_at = 0;
	CHECK(sim_run(s, 2000) == 0);
	CHECK(leader_of(s) == l && tag_applied(f, 6) && same_applied(s, l, f) == 0);

	sim_free(s);

	return mem_clean();
}

/*
 * Heartbeats leave faster than their answers come back, so two refusals of a follower that is
 * behind are on the way at once and the leader sends the same entries twice. When the second copy
 * arrives, the follower holds the entries and cannot read them back: it refuses, and its log stays
 * as it is. The leader goes on from the follower's last entry and does not ask for that read again.
 */
static int test_resend_after_two_refusals(void)
{
	sim_t *s = &g_sim;

	memset(s, 0, sizeof(*s));
	s->request_ms = 20;

	for (int32_t id = 1; id <= NODES; id++) {
		CHECK(node_start(s, id, 0, 0) == 0);
	}

	CHECK(sim_run(s, 10000) == 0);

	node_t *l = leader_of(s);

	CHECK(l != NULL);

	for (uint8_t t = 1; t <= 3; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 2000) == 0);

	node_t *f = &s->nodes[l->id % NODES];
	uint64_t at = f->log_n;
	uint64_t tail = at + 2;
	uint64_t term = rr_consensus_term(l->c);

	CHECK(l->log_n == at);
	s->cut[l->id][f->id] = 1;

	for (uint8_t t = 4; t <= 5; t++) {
		CHECK(propose_tag(l, t) == 0 && sim_run(s, 50) == 0);
	}

	CHECK(sim_run(s, 100) == 0);
	CHECK(l->applied_n == tail && f->log_n == at && leader_of(s) == l);

	g_read_warns = 0;
	rr_log_set_sink(count_read_warns, NULL);
	f->nomem_at = at + 1;
	s->cut[l->id][f->id] = 0;

	int ran = 0;

	for (int i = 0; i < 100 && ran == 0 && f->failed_reads == 0; i++) {
		ran = sim_step(s);
	}

	/* The first copy is in the log. The second one was refused at its first entry. */
	bool once = ran == 0 && f->failed_reads == 1 && f->log_n == tail;
	size_t tries = s->append_tries[f->id];

	ran = ran != 0 ? ran : sim_run(s, 3000);
	rr_log_set_sink(NULL, NULL);
	CHECK(ran == 0 && once);
	CHECK(f->failed_reads == 1 && g_read_warns == 1 && s->append_tries[f->id] - tries <= 1);
	CHECK(l->log_n == tail && f->log_n == tail && leader_of(s) == l);
	CHECK(rr_consensus_term(l->c) == term && rr_consensus_term(f->c) == term);

	f->nomem_at = 0;
	CHECK(propose_tag(l, 6) == 0 && sim_run(s, 1000) == 0);
	CHECK(f->log_n == tail + 1 && same_applied(s, l, f) == 0);

	sim_free(s);

	return mem_clean();
}

/*
 * The leader's last entry is the follower's last entry, and on the follower every read below it
 * keeps failing. A late copy of the entry before the last one is refused. The leader then goes on
 * after the last entry, so the follower reads nothing below its tail again. Sending the last entry
 * once more would start a loop: one refusal per message until a read works.
 */
static int test_refused_entries_with_reads_that_keep_failing(void)
{
	sim_t *s = &g_sim;
	node_t *l = NULL;
	rr_consensus_entry_t e;
	rr_consensus_msg_t m;

	CHECK(start_three(s, &l) == 0);

	for (uint8_t t = 1; t <= 4; t++) {
		CHECK(propose_tag(l, t) == 0);
	}

	CHECK(sim_run(s, 2000) == 0);

	node_t *f = &s->nodes[l->id % NODES];
	size_t tail = f->log_n;
	uint64_t term = rr_consensus_term(l->c);
	uint64_t id = s->append_id[f->id];

	CHECK(tail > 4 && tail == l->log_n && same_applied(s, l, f) == 0);

	/* The copy has the id of a heartbeat that just left: its answer is not an old one. */
	for (int i = 0; i < 100 && s->append_id[f->id] == id; i++) {
		CHECK(sim_step(s) == 0);
	}

	CHECK(s->append_id[f->id] != id);
	memset(&e, 0, sizeof(e));
	memset(&m, 0, sizeof(m));
	e.index = tail - 1;
	e.term = l->log[tail - 2].term;
	e.kind = l->log[tail - 2].kind;
	e.payload = l->log[tail - 2].data;
	e.payload_len = l->log[tail - 2].len;
	m.type = RR_CONSENSUS_APPEND_REQ;
	m.term = term;
	m.leader_id = l->id;
	m.msg_id = s->append_id[f->id];
	m.prev_log_idx = tail - 2;
	m.prev_log_term = l->log[tail - 3].term;
	m.leader_commit = tail;
	m.entries = &e;
	m.entry_count = 1;

	g_read_warns = 0;
	rr_log_set_sink(count_read_warns, NULL);
	f->nomem_at = tail - 1;

	rr_status_t st = rr_consensus_recv(f->c, l->id, &m);
	size_t tries = s->append_tries[f->id];
	int ran = sim_run(s, 3000);

	rr_log_set_sink(NULL, NULL);
	tries = s->append_tries[f->id] - tries;
	CHECK(st == RR_OK && ran == 0);
	CHECK(l->log_n == tail && f->log_n == tail && leader_of(s) == l);
	CHECK(rr_consensus_term(l->c) == term && rr_consensus_term(f->c) == term);

	CHECK(tries == 0 && f->failed_reads == 1 && g_read_warns == 1);

	f->nomem_at = 0;
	CHECK(sim_run(s, 500) == 0);
	tries = s->append_tries[f->id];
	CHECK(propose_tag(l, 5) == 0 && sim_run(s, 1000) == 0);
	CHECK(s->append_tries[f->id] == tries + 1 && f->log_n == tail + 1);
	CHECK(same_applied(s, l, f) == 0);

	sim_free(s);

	return mem_clean();
}

int main(void)
{
	rr_consensus_init();

	int rc = test_election_and_replication() | test_failover_truncates_stale_tail() |
	         test_lagging_follower_reads_the_log() | test_unwritten_entries_stay_until_written() |
	         test_an_entry_not_kept_is_trimmed() | test_kept_entries_stay_within_the_budget() |
	         test_an_entry_above_the_budget_is_kept_alone() | test_catch_up_reads_once_per_tick() |
	         test_log_floor_needs_snapshot() | test_snapshot_transfer() | test_snapshot_install() |
	         test_snapshot_load_stops() | test_readd_replays_removal() |
	         test_readd_reaches_lagging_follower() | test_seeded_voter_replays_its_add() |
	         test_seed_floor_ends() | test_genuine_removal_stops() | test_committed_conflict() |
	         test_committed_floor() | test_inflight_limit() | test_inflight_limit_changes() |
	         test_leader_alive_holds_off_election() | test_follower_replies_after_sync() |
	         test_membership() | test_voter_that_lost_its_log_is_sent_it_again() |
	         test_not_electable() | test_learner_never_leads() | test_apply_disabled() |
	         test_deleted_entry_is_not_sent() | test_transfer_to_voter() |
	         test_transfer_refuses_learner() | test_transfer_times_out() |
	         test_timeout_now_from_follower_dropped() | test_read_confirm() |
	         test_admit_unknown_leader() | test_no_vote_with_an_unread_tail() |
	         test_failed_read_of_the_previous_entry() | test_resent_entries_with_a_failed_read() |
	         test_deleted_previous_entry_waits_for_the_floor() |
	         test_read_of_the_previous_entry_keeps_failing() | test_resend_after_two_refusals() |
	         test_refused_entries_with_reads_that_keep_failing();

	if (rc == 0) {
		puts("cluster ok");
	}

	return rc;
}
