/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/cursor.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/net/protocol.h"
#include "ratchet/server/server.h"
#include "server_clock_internal.h"
#include "server_state_internal.h"

#define CUR_BUF_BYTES RR_NET_AUX_BODY_MAX

rr_status_t rr_srvcur_init(rr_server_group_t *g)
{
	rr_status_t st = rr_cursor_table_create(&g->cur_local);

	if (st == RR_OK) {
		st = rr_cursor_table_create(&g->cur_pending);
	}

	if (st == RR_OK) {
		st = rr_cursor_table_create(&g->sub_hw);
	}

	if (st == RR_OK && g->srv->cur_buf == NULL) {
		g->srv->cur_buf = rr_alloc(RR_MEM_DELIVERY, CUR_BUF_BYTES);
		st = g->srv->cur_buf == NULL ? RR_ERR_NOMEM : RR_OK;
	}

	return st;
}

void rr_srvcur_destroy(rr_server_group_t *g)
{
	rr_cursor_table_destroy(g->cur_local);
	rr_cursor_table_destroy(g->cur_pending);
	rr_cursor_table_destroy(g->sub_hw);
	g->sub_hw = NULL;
	g->cur_local = NULL;
	g->cur_pending = NULL;
}

static const rr_cursor_table_t *replicated(const rr_server_group_t *g)
{
	return rr_apply_cursors(g->replay.apply);
}

/* True when generation gen and value v are ahead of the row r. No row is generation 0, value 0. */
static bool ahead_of(const rr_cursor_t *r, uint32_t gen, uint64_t v)
{
	uint32_t rg = r != NULL ? r->generation : 0;
	uint64_t rv = r != NULL ? r->value : 0;

	return gen > rg || (gen == rg && v > rv);
}

static bool beats_replicated(const rr_server_group_t *g, const rr_cursor_t *c)
{
	return ahead_of(rr_cursor_table_find(replicated(g), c->topic_id, c->name), c->generation,
	                c->value);
}

void rr_srvcur_get(const rr_server_group_t *g, uint32_t topic_id, const char *name,
                   int replicated_only, uint32_t *generation, uint64_t *value)
{
	const rr_cursor_t *r = rr_cursor_table_find(replicated(g), topic_id, name);
	const rr_cursor_t *l =
	    replicated_only ? NULL : rr_cursor_table_find(g->cur_local, topic_id, name);
	const rr_cursor_t *best = r;

	if (l != NULL && ahead_of(r, l->generation, l->value)) {
		best = l;
	}

	*generation = best != NULL ? best->generation : 0;
	*value = best != NULL ? best->value : 0;
}

rr_status_t rr_srvcur_ack(rr_server_group_t *g, uint32_t topic_id, const char *name,
                          uint32_t generation, uint64_t value)
{
	uint64_t next_seq = 0;

	if (!rr_topic_name_valid(name)) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_apply_topic_next_seq(g->replay.apply, topic_id, &next_seq);

	if (st != RR_OK) {
		return st;
	}

	if (value >= next_seq) {
		return RR_ERR_INVALID;
	}

	uint32_t have_gen = 0;
	uint64_t have_value = 0;

	rr_srvcur_get(g, topic_id, name, 0, &have_gen, &have_value);

	if (generation < have_gen) {
		return RR_ERR_CONFLICT;
	}

	st = rr_cursor_table_update(g->cur_local, topic_id, name, generation, value);

	if (st == RR_OK) {
		g->cur_dirty = true;
	}

	return st;
}

void rr_srvcur_capture(rr_server_group_t *g)
{
	rr_meta_cursor_t *rows = NULL;
	size_t n = 0;

	if (g->cur_local == NULL) {
		return;
	}

	size_t count = rr_cursor_table_count(g->cur_local);

	if (count > 0) {
		rows = rr_alloc(RR_MEM_DELIVERY, count * sizeof(*rows));

		if (rows == NULL) {
			RR_LOG_WARN("cannot save the local cursors: out of memory");
			return;
		}
	}

	for (size_t i = 0; i < count; i++) {
		const rr_cursor_t *c = rr_cursor_table_row(g->cur_local, i);

		if (!beats_replicated(g, c)) {
			continue;
		}

		rows[n].topic_id = c->topic_id;
		rows[n].generation = c->generation;
		rows[n].value = c->value;
		memcpy(rows[n].name, c->name, sizeof(rows[n].name));
		n++;
	}

	rr_status_t st = rr_meta_set_local_cursors(&g->replay.meta, rows, n);

	if (st != RR_OK) {
		RR_LOG_WARN("cannot save the local cursors, status %d", (int) st);
	}

	rr_free(rows);
}

void rr_srvcur_load(rr_server_group_t *g)
{
	const rr_meta_t *m = &g->replay.meta;
	size_t n = m->local_cursor_count;
	rr_cursor_t *rows = NULL;

	if (n == 0) {
		return;
	}

	rows = rr_alloc(RR_MEM_DELIVERY, n * sizeof(*rows));

	if (rows == NULL) {
		RR_LOG_WARN("cannot load the local cursors: out of memory");
		return;
	}

	for (size_t i = 0; i < n; i++) {
		memset(&rows[i], 0, sizeof(rows[i]));
		rows[i].topic_id = m->local_cursors[i].topic_id;
		rows[i].generation = m->local_cursors[i].generation;
		rows[i].value = m->local_cursors[i].value;
		memcpy(rows[i].name, m->local_cursors[i].name, sizeof(rows[i].name));
	}

	rr_status_t st = rr_cursor_table_load(g->cur_local, rows, n);

	if (st != RR_OK) {
		RR_LOG_WARN("cannot load the local cursors, status %d: consumers may see redeliveries",
		            (int) st);
	}

	rr_free(rows);
}

typedef rr_status_t (*emit_fn)(rr_server_group_t *g, const uint8_t *buf, size_t len);

static rr_status_t emit_batch(rr_server_group_t *g, uint32_t count, size_t len, emit_fn emit)
{
	rr_status_t st = rr_cursor_head_encode(RR_CURSOR_OP_UPDATE, count, g->srv->cur_buf);

	return st == RR_OK ? emit(g, g->srv->cur_buf, len) : st;
}

/* Emit the rows of src that are ahead of the replicated table, in batches that fit the buffer. */
static rr_status_t emit_rows(rr_server_group_t *g, const rr_cursor_table_t *src, emit_fn emit)
{
	size_t used = RR_CURSOR_HEAD_BYTES;
	uint32_t count = 0;

	for (size_t i = 0; i < rr_cursor_table_count(src); i++) {
		const rr_cursor_t *c = rr_cursor_table_row(src, i);

		if (!beats_replicated(g, c)) {
			continue;
		}

		size_t need = RR_CURSOR_ROW_FIXED_BYTES + strlen(c->name);

		if (count > 0 && (used + need > CUR_BUF_BYTES || count == RR_CURSOR_ROWS_PER_ENTRY_MAX)) {
			rr_status_t st = emit_batch(g, count, used, emit);

			if (st != RR_OK) {
				return st;
			}

			used = RR_CURSOR_HEAD_BYTES;
			count = 0;
		}

		rr_cursor_row_t row;
		size_t n = 0;

		memset(&row, 0, sizeof(row));
		row.topic_id = c->topic_id;
		row.generation = c->generation;
		row.value = c->value;
		memcpy(row.name, c->name, sizeof(row.name));

		if (rr_cursor_row_encode(RR_CURSOR_OP_UPDATE, &row, g->srv->cur_buf + used,
		                         CUR_BUF_BYTES - used, &n) != RR_OK) {
			return RR_ERR_INVALID;
		}

		used += n;
		count++;
	}

	return count > 0 ? emit_batch(g, count, used, emit) : RR_OK;
}

static rr_status_t fill_entry(void *ctx, uint8_t *out, size_t len)
{
	memcpy(out, ctx, len);
	return RR_OK;
}

static rr_status_t emit_propose(rr_server_group_t *g, const uint8_t *buf, size_t len)
{
	RR_UNUSED(buf);

	if (rr_server_queue_room(g->srv) == 0) {
		return RR_ERR_NOMEM;
	}

	/* buf is g->srv->cur_buf. It is copied into the entry here, so the next batch may reuse it. */
	return rr_consensus_propose(g->consensus, RR_TXLOG_CURSOR, len, fill_entry, g->srv->cur_buf,
	                            &g->cursor_index);
}

static rr_status_t emit_send(rr_server_group_t *g, const uint8_t *buf, size_t len)
{
	return rr_net_peers_send_aux(g->srv->net, g->id, g->cur_target, RR_NET_FRAME_CURSOR_UPDATE, buf,
	                             len);
}

static void flush_leader(rr_server_group_t *g)
{
	/* One entry in flight: the next flush waits until it is applied. */
	if (g->cursor_index > rr_consensus_applied_index(g->consensus)) {
		return;
	}

	for (size_t i = 0; i < rr_cursor_table_count(g->cur_local); i++) {
		const rr_cursor_t *c = rr_cursor_table_row(g->cur_local, i);

		if (beats_replicated(g, c)) {
			rr_status_t st = rr_cursor_table_update(g->cur_pending, c->topic_id, c->name,
			                                        c->generation, c->value);

			RR_UNUSED(st);
		}
	}

	if (rr_cursor_table_count(g->cur_pending) == 0) {
		return;
	}

	rr_status_t st = emit_rows(g, g->cur_pending, emit_propose);

	if (st == RR_OK) {
		rr_cursor_table_clear(g->cur_pending);
	} else {
		RR_LOG_WARN("cannot propose the cursors, status %d (ack_flush_interval = %llu ms)",
		            (int) st, (unsigned long long) g->srv->cfg.global.ack_flush_interval_ms);
	}
}

static void flush_follower(rr_server_group_t *g)
{
	int32_t leader = rr_consensus_leader_id(g->consensus);

	if (g->srv->net == NULL || leader <= 0) {
		return;
	}

	g->cur_target = leader;

	rr_status_t st = emit_rows(g, g->cur_local, emit_send);

	if (st != RR_OK) {
		RR_LOG_WARN("cannot send the cursors to node %d, status %d", (int) leader, (int) st);
	}
}

void rr_srvcur_tick(rr_server_group_t *g)
{
	uint64_t now = 0;

	if (rr_srvclock_us(&now) != RR_OK ||
	    now - g->cur_flush_us < g->srv->cfg.global.ack_flush_interval_ms * 1000ull) {
		return;
	}

	g->cur_flush_us = now;

	if (rr_consensus_is_leader(g->consensus)) {
		flush_leader(g);
		return;
	}

	/* Cursors that arrived while this node led may be stale: the senders send them again. */
	rr_cursor_table_clear(g->cur_pending);
	flush_follower(g);
}

bool rr_srvcur_stream_quiet(const rr_server_group_t *g, uint32_t topic_id, const char *name)
{
	const rr_cursor_t *local = rr_cursor_table_find(g->cur_local, topic_id, name);

	return rr_cursor_table_find(g->cur_pending, topic_id, name) == NULL &&
	       (local == NULL || !beats_replicated(g, local));
}

void rr_srvcur_expedite(rr_server_group_t *g)
{
	g->cur_flush_us = 0;
}

rr_status_t rr_srvcur_seek(rr_server_group_t *g, uint32_t topic_id, const char *name,
                           uint32_t expected, uint64_t value)
{
	uint8_t buf[RR_CURSOR_HEAD_BYTES + RR_CURSOR_ROW_FIXED_BYTES + RR_TOPIC_NAME_MAX];
	rr_cursor_row_t row;
	size_t n = 0;

	memset(&row, 0, sizeof(row));
	row.topic_id = topic_id;
	row.generation = expected + 1u;
	row.expected_generation = expected;
	row.value = value;
	memcpy(row.name, name, strlen(name) + 1u);

	if (rr_cursor_head_encode(RR_CURSOR_OP_SET, 1, buf) != RR_OK ||
	    rr_cursor_row_encode(RR_CURSOR_OP_SET, &row, buf + RR_CURSOR_HEAD_BYTES,
	                         sizeof(buf) - RR_CURSOR_HEAD_BYTES, &n) != RR_OK) {
		return RR_ERR_INVALID;
	}

	if (rr_consensus_is_leader(g->consensus)) {
		uint64_t index = 0;

		if (rr_server_queue_room(g->srv) == 0) {
			return RR_ERR_NOMEM;
		}

		return rr_consensus_propose(g->consensus, RR_TXLOG_CURSOR, RR_CURSOR_HEAD_BYTES + n,
		                            fill_entry, buf, &index);
	}

	if (g->srv->net == NULL || rr_consensus_leader_id(g->consensus) <= 0) {
		return RR_ERR_DENIED;
	}

	return rr_net_peers_send_aux(g->srv->net, g->id, rr_consensus_leader_id(g->consensus),
	                             RR_NET_FRAME_CURSOR_UPDATE, buf, RR_CURSOR_HEAD_BYTES + n);
}

/* The leader proposes a SET that a follower sent, when it still fits the applied generation. */
static rr_status_t propose_set(rr_server_group_t *g, const uint8_t *body, size_t len,
                               const rr_cursor_row_t *row)
{
	const rr_cursor_t *have = rr_cursor_table_find(replicated(g), row->topic_id, row->name);
	uint64_t index = 0;

	if ((have != NULL ? have->generation : 0) != row->expected_generation ||
	    rr_server_queue_room(g->srv) == 0) {
		return RR_OK;
	}

	/* fill_entry copies at once, so the batch buffer is free to hold the payload. */
	memcpy(g->srv->cur_buf, body, len);
	return rr_consensus_propose(g->consensus, RR_TXLOG_CURSOR, len, fill_entry, g->srv->cur_buf,
	                            &index);
}

rr_status_t rr_srvcur_on_frame(void *ctx, int32_t from, uint8_t type, const uint8_t *body,
                               size_t len)
{
	rr_server_group_t *g = ctx;
	rr_cursor_reader_t r;
	rr_cursor_row_t row;

	if (type != RR_NET_FRAME_CURSOR_UPDATE || rr_cursor_reader_open(body, len, &r) != RR_OK ||
	    (r.op != RR_CURSOR_OP_UPDATE && r.op != RR_CURSOR_OP_SET)) {
		RR_LOG_WARN("node %d sent a bad cursor frame", (int) from);
		return RR_ERR_INVALID;
	}

	/* Check every row first: a bad frame closes the link and adds nothing. */
	rr_cursor_reader_t scan = r;

	for (uint32_t i = 0; i < scan.count; i++) {
		if (rr_cursor_reader_next(&scan, &row) != RR_OK) {
			RR_LOG_WARN("node %d sent a bad cursor frame", (int) from);
			return RR_ERR_INVALID;
		}
	}

	if (rr_cursor_reader_finish(&scan) != RR_OK) {
		RR_LOG_WARN("node %d sent a bad cursor frame", (int) from);
		return RR_ERR_INVALID;
	}

	/* A node that is not the leader drops the frame: the sender sends it again to the leader. */
	if (!rr_consensus_is_leader(g->consensus)) {
		return RR_OK;
	}

	if (r.op == RR_CURSOR_OP_SET) {
		return rr_cursor_reader_next(&r, &row) == RR_OK ? propose_set(g, body, len, &row)
		                                                : RR_ERR_INVALID;
	}

	for (uint32_t i = 0; i < r.count; i++) {
		if (rr_cursor_reader_next(&r, &row) != RR_OK) {
			return RR_ERR_INVALID;
		}

		rr_status_t st = rr_cursor_table_update(g->cur_pending, row.topic_id, row.name,
		                                        row.generation, row.value);

		if (st == RR_ERR_NOMEM) {
			return st;
		}
	}

	/* A follower sends at most once an interval, so this costs one entry per node an interval. */
	rr_srvcur_expedite(g);
	return RR_OK;
}

void rr_server_cursor_get(const rr_server_t *srv, uint32_t group_id, uint32_t topic_id,
                          const char *name, int replicated_only, uint32_t *generation,
                          uint64_t *value)
{
	const rr_server_group_t *g = rr_server_group_find_data_const(srv, group_id);

	if (g == NULL) {
		*generation = 0;
		*value = 0;
		return;
	}

	rr_srvcur_get(g, topic_id, name, replicated_only, generation, value);
}

rr_status_t rr_server_cursor_ack(rr_server_t *srv, uint32_t group_id, uint32_t topic_id,
                                 const char *name, uint32_t generation, uint64_t value)
{
	rr_server_group_t *g = rr_server_group_find_data(srv, group_id);

	if (g == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	return rr_srvcur_ack(g, topic_id, name, generation, value);
}

rr_status_t rr_server_cursor_seek(rr_server_t *srv, uint32_t group_id, uint32_t topic_id,
                                  const char *name, uint32_t expected_generation, uint64_t value)
{
	if (!rr_topic_name_valid(name) || expected_generation == UINT32_MAX) {
		return RR_ERR_INVALID;
	}

	rr_server_group_t *g = rr_server_group_find_data(srv, group_id);

	if (g == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	return rr_srvcur_seek(g, topic_id, name, expected_generation, value);
}
