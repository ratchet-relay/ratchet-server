#include <stdbool.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/cursor.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/clock.h"
#include "ratchet/server/server.h"
#include "server_state_internal.h"

#define CUR_BUF_BYTES RR_NET_AUX_BODY_MAX

rr_status_t rr_srvcur_init(struct rr_server *srv)
{
	rr_status_t st = rr_cursor_table_create(&srv->cur_local);

	if (st == RR_OK) {
		st = rr_cursor_table_create(&srv->cur_pending);
	}

	if (st == RR_OK) {
		st = rr_cursor_table_create(&srv->sub_hw);
	}

	if (st == RR_OK) {
		srv->cur_buf = rr_alloc(RR_MEM_DELIVERY, CUR_BUF_BYTES);
		st = srv->cur_buf == NULL ? RR_ERR_NOMEM : RR_OK;
	}

	return st;
}

void rr_srvcur_destroy(struct rr_server *srv)
{
	rr_cursor_table_destroy(srv->cur_local);
	rr_cursor_table_destroy(srv->cur_pending);
	rr_cursor_table_destroy(srv->sub_hw);
	rr_free(srv->cur_buf);
	srv->sub_hw = NULL;
	srv->cur_local = NULL;
	srv->cur_pending = NULL;
	srv->cur_buf = NULL;
}

static const rr_cursor_table_t *replicated(const struct rr_server *srv)
{
	return rr_apply_cursors(srv->data.replay.apply);
}

/* True when generation g and value v are ahead of the row r. No row is generation 0, value 0. */
static bool ahead_of(const rr_cursor_t *r, uint32_t g, uint64_t v)
{
	uint32_t rg = r != NULL ? r->generation : 0;
	uint64_t rv = r != NULL ? r->value : 0;

	return g > rg || (g == rg && v > rv);
}

static bool beats_replicated(const struct rr_server *srv, const rr_cursor_t *c)
{
	return ahead_of(rr_cursor_table_find(replicated(srv), c->topic_id, c->name), c->generation,
	                c->value);
}

void rr_server_cursor_get(const rr_server_t *srv, uint32_t topic_id, const char *name,
                          int replicated_only, uint32_t *generation, uint64_t *value)
{
	const rr_cursor_t *r = rr_cursor_table_find(replicated(srv), topic_id, name);
	const rr_cursor_t *l =
	    replicated_only ? NULL : rr_cursor_table_find(srv->cur_local, topic_id, name);
	const rr_cursor_t *best = r;

	if (l != NULL && ahead_of(r, l->generation, l->value)) {
		best = l;
	}

	*generation = best != NULL ? best->generation : 0;
	*value = best != NULL ? best->value : 0;
}

rr_status_t rr_server_cursor_ack(rr_server_t *srv, uint32_t topic_id, const char *name,
                                 uint32_t generation, uint64_t value)
{
	uint64_t next_seq = 0;

	if (!rr_topic_name_valid(name)) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_apply_topic_next_seq(srv->data.replay.apply, topic_id, &next_seq);

	if (st != RR_OK) {
		return st;
	}

	if (value >= next_seq) {
		return RR_ERR_INVALID;
	}

	uint32_t have_gen = 0;
	uint64_t have_value = 0;

	rr_server_cursor_get(srv, topic_id, name, 0, &have_gen, &have_value);

	if (generation < have_gen) {
		return RR_ERR_CONFLICT;
	}

	st = rr_cursor_table_update(srv->cur_local, topic_id, name, generation, value);

	if (st == RR_OK) {
		srv->cur_dirty = true;
	}

	return st;
}

void rr_srvcur_capture(struct rr_server *srv)
{
	rr_meta_cursor_t *rows = NULL;
	size_t n = 0;

	if (srv->cur_local == NULL) {
		return;
	}

	size_t count = rr_cursor_table_count(srv->cur_local);

	if (count > 0) {
		rows = rr_alloc(RR_MEM_DELIVERY, count * sizeof(*rows));

		if (rows == NULL) {
			RR_LOG_WARN("cannot save the local cursors: out of memory");
			return;
		}
	}

	for (size_t i = 0; i < count; i++) {
		const rr_cursor_t *c = rr_cursor_table_row(srv->cur_local, i);

		if (!beats_replicated(srv, c)) {
			continue;
		}

		rows[n].topic_id = c->topic_id;
		rows[n].generation = c->generation;
		rows[n].value = c->value;
		memcpy(rows[n].name, c->name, sizeof(rows[n].name));
		n++;
	}

	rr_status_t st = rr_meta_set_local_cursors(&srv->data.replay.meta, rows, n);

	if (st != RR_OK) {
		RR_LOG_WARN("cannot save the local cursors, status %d", (int) st);
	}

	rr_free(rows);
}

void rr_srvcur_load(struct rr_server *srv)
{
	const rr_meta_t *m = &srv->data.replay.meta;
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

	rr_status_t st = rr_cursor_table_load(srv->cur_local, rows, n);

	if (st != RR_OK) {
		RR_LOG_WARN("cannot load the local cursors, status %d: consumers may see redeliveries",
		            (int) st);
	}

	rr_free(rows);
}

typedef rr_status_t (*emit_fn)(struct rr_server *srv, const uint8_t *buf, size_t len);

static rr_status_t emit_batch(struct rr_server *srv, uint32_t count, size_t len, emit_fn emit)
{
	rr_status_t st = rr_cursor_head_encode(RR_CURSOR_OP_UPDATE, count, srv->cur_buf);

	return st == RR_OK ? emit(srv, srv->cur_buf, len) : st;
}

/* Emit the rows of src that are ahead of the replicated table, in batches that fit the buffer. */
static rr_status_t emit_rows(struct rr_server *srv, const rr_cursor_table_t *src, emit_fn emit)
{
	size_t used = RR_CURSOR_HEAD_BYTES;
	uint32_t count = 0;

	for (size_t i = 0; i < rr_cursor_table_count(src); i++) {
		const rr_cursor_t *c = rr_cursor_table_row(src, i);

		if (!beats_replicated(srv, c)) {
			continue;
		}

		size_t need = RR_CURSOR_ROW_FIXED_BYTES + strlen(c->name);

		if (count > 0 && (used + need > CUR_BUF_BYTES || count == RR_CURSOR_ROWS_PER_ENTRY_MAX)) {
			rr_status_t st = emit_batch(srv, count, used, emit);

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

		if (rr_cursor_row_encode(RR_CURSOR_OP_UPDATE, &row, srv->cur_buf + used,
		                         CUR_BUF_BYTES - used, &n) != RR_OK) {
			return RR_ERR_INVALID;
		}

		used += n;
		count++;
	}

	return count > 0 ? emit_batch(srv, count, used, emit) : RR_OK;
}

static rr_status_t fill_entry(void *ctx, uint8_t *out, size_t len)
{
	memcpy(out, ctx, len);
	return RR_OK;
}

static rr_status_t emit_propose(struct rr_server *srv, const uint8_t *buf, size_t len)
{
	RR_UNUSED(buf);

	if (rr_server_queue_room(srv) == 0) {
		return RR_ERR_NOMEM;
	}

	/* buf is srv->cur_buf. It is copied into the entry here, so the next batch may reuse it. */
	return rr_consensus_propose(srv->data.consensus, RR_TXLOG_CURSOR, len, fill_entry, srv->cur_buf,
	                            &srv->cursor_index);
}

static rr_status_t emit_send(struct rr_server *srv, const uint8_t *buf, size_t len)
{
	return rr_net_peers_send_aux(srv->net, RR_SERVER_GROUP_ID, srv->cur_target,
	                             RR_NET_FRAME_CURSOR_UPDATE, buf, len);
}

static void flush_leader(struct rr_server *srv)
{
	/* One entry in flight: the next flush waits until it is applied. */
	if (srv->cursor_index > rr_consensus_applied_index(srv->data.consensus)) {
		return;
	}

	for (size_t i = 0; i < rr_cursor_table_count(srv->cur_local); i++) {
		const rr_cursor_t *c = rr_cursor_table_row(srv->cur_local, i);

		if (beats_replicated(srv, c)) {
			rr_status_t st = rr_cursor_table_update(srv->cur_pending, c->topic_id, c->name,
			                                        c->generation, c->value);

			RR_UNUSED(st);
		}
	}

	if (rr_cursor_table_count(srv->cur_pending) == 0) {
		return;
	}

	rr_status_t st = emit_rows(srv, srv->cur_pending, emit_propose);

	if (st == RR_OK) {
		rr_cursor_table_clear(srv->cur_pending);
	} else {
		RR_LOG_WARN("cannot propose the cursors, status %d (ack_flush_interval = %llu ms)",
		            (int) st, (unsigned long long) srv->cfg.global.ack_flush_interval_ms);
	}
}

static void flush_follower(struct rr_server *srv)
{
	int32_t leader = rr_consensus_leader_id(srv->data.consensus);

	if (srv->net == NULL || leader <= 0) {
		return;
	}

	srv->cur_target = leader;

	rr_status_t st = emit_rows(srv, srv->cur_local, emit_send);

	if (st != RR_OK) {
		RR_LOG_WARN("cannot send the cursors to node %d, status %d", (int) leader, (int) st);
	}
}

void rr_srvcur_tick(struct rr_server *srv)
{
	uint64_t now = 0;

	if (rr_clock_monotonic_us(&now) != RR_OK ||
	    now - srv->cur_flush_us < srv->cfg.global.ack_flush_interval_ms * 1000ull) {
		return;
	}

	srv->cur_flush_us = now;

	if (rr_consensus_is_leader(srv->data.consensus)) {
		flush_leader(srv);
		return;
	}

	/* Cursors that arrived while this node led may be stale: the senders send them again. */
	rr_cursor_table_clear(srv->cur_pending);
	flush_follower(srv);
}

bool rr_srvcur_stream_quiet(const struct rr_server *srv, uint32_t topic_id, const char *name)
{
	const rr_cursor_t *local = rr_cursor_table_find(srv->cur_local, topic_id, name);

	return rr_cursor_table_find(srv->cur_pending, topic_id, name) == NULL &&
	       (local == NULL || !beats_replicated(srv, local));
}

void rr_srvcur_expedite(struct rr_server *srv)
{
	srv->cur_flush_us = 0;
}

rr_status_t rr_srvcur_seek(struct rr_server *srv, uint32_t topic_id, const char *name,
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

	if (rr_consensus_is_leader(srv->data.consensus)) {
		uint64_t index = 0;

		if (rr_server_queue_room(srv) == 0) {
			return RR_ERR_NOMEM;
		}

		return rr_consensus_propose(srv->data.consensus, RR_TXLOG_CURSOR, RR_CURSOR_HEAD_BYTES + n,
		                            fill_entry, buf, &index);
	}

	if (srv->net == NULL || rr_consensus_leader_id(srv->data.consensus) <= 0) {
		return RR_ERR_DENIED;
	}

	return rr_net_peers_send_aux(srv->net, RR_SERVER_GROUP_ID,
	                             rr_consensus_leader_id(srv->data.consensus),
	                             RR_NET_FRAME_CURSOR_UPDATE, buf, RR_CURSOR_HEAD_BYTES + n);
}

rr_status_t rr_server_cursor_seek(rr_server_t *srv, uint32_t topic_id, const char *name,
                                  uint32_t expected_generation, uint64_t value)
{
	if (!rr_topic_name_valid(name) || expected_generation == UINT32_MAX) {
		return RR_ERR_INVALID;
	}

	return rr_srvcur_seek(srv, topic_id, name, expected_generation, value);
}

/* The leader proposes a SET that a follower sent, when it still fits the applied generation. */
static rr_status_t propose_set(struct rr_server *srv, const uint8_t *body, size_t len,
                               const rr_cursor_row_t *row)
{
	const rr_cursor_t *have = rr_cursor_table_find(replicated(srv), row->topic_id, row->name);
	uint64_t index = 0;

	if ((have != NULL ? have->generation : 0) != row->expected_generation ||
	    rr_server_queue_room(srv) == 0) {
		return RR_OK;
	}

	/* fill_entry copies at once, so the batch buffer is free to hold the payload. */
	memcpy(srv->cur_buf, body, len);
	return rr_consensus_propose(srv->data.consensus, RR_TXLOG_CURSOR, len, fill_entry, srv->cur_buf,
	                            &index);
}

rr_status_t rr_srvcur_on_frame(void *ctx, int32_t from, uint8_t type, const uint8_t *body,
                               size_t len)
{
	struct rr_server *srv = ctx;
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
	if (!rr_consensus_is_leader(srv->data.consensus)) {
		return RR_OK;
	}

	if (r.op == RR_CURSOR_OP_SET) {
		return rr_cursor_reader_next(&r, &row) == RR_OK ? propose_set(srv, body, len, &row)
		                                                : RR_ERR_INVALID;
	}

	for (uint32_t i = 0; i < r.count; i++) {
		if (rr_cursor_reader_next(&r, &row) != RR_OK) {
			return RR_ERR_INVALID;
		}

		rr_status_t st = rr_cursor_table_update(srv->cur_pending, row.topic_id, row.name,
		                                        row.generation, row.value);

		if (st == RR_ERR_NOMEM) {
			return st;
		}
	}

	/* A follower sends at most once an interval, so this costs one entry per node an interval. */
	rr_srvcur_expedite(srv);
	return RR_OK;
}
