/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/lease.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/net/protocol.h"
#include "ratchet/server/server.h"
#include "server_clock_internal.h"
#include "server_state_internal.h"

#define LEASE_BUF_BYTES RR_NET_AUX_BODY_MAX

/* Rows in one frame of a node to the leader: well inside RR_NET_AUX_BODY_MAX. */
#define LEASE_ROWS_PER_FRAME 512u

/* A release is sent this many times, once at once and then at each refresh. */
#define LEASE_RELEASE_SENDS 3u

/* The refresh interval is the flush interval, but never longer than this. */
#define LEASE_REFRESH_MAX_MS 1000u

/* The most releases that wait to be sent. */
#define LEASE_RELEASE_MAX 4096u

rr_status_t rr_srvlease_init(rr_server_group_t *g)
{
	rr_status_t st = rr_standby_create(&g->lease_local);

	if (st == RR_OK) {
		st = rr_standby_create(&g->lease_registry);
	}

	if (st == RR_OK) {
		st = rr_standby_create(&g->lease_released);
	}

	if (st == RR_OK && g->srv->lease_buf == NULL) {
		g->srv->lease_buf = rr_alloc(RR_MEM_DELIVERY, LEASE_BUF_BYTES);
		st = g->srv->lease_buf == NULL ? RR_ERR_NOMEM : RR_OK;
	}

	return st;
}

void rr_srvlease_destroy(rr_server_group_t *g)
{
	rr_standby_destroy(g->lease_local);
	rr_standby_destroy(g->lease_registry);
	rr_standby_destroy(g->lease_released);
	rr_free(g->lease_rel);
	g->lease_local = NULL;
	g->lease_registry = NULL;
	g->lease_released = NULL;
	g->lease_rel = NULL;
	g->lease_rel_count = 0;
	g->lease_rel_cap = 0;
}

static uint32_t self_id(const rr_server_group_t *g)
{
	return g->srv->cfg.global.node_id;
}

static uint64_t interval_us(const rr_server_group_t *g)
{
	uint64_t ms = g->srv->cfg.global.ack_flush_interval_ms;

	return (ms > LEASE_REFRESH_MAX_MS ? LEASE_REFRESH_MAX_MS : ms) * 1000ull;
}

/* The leader that a follower sends to, or 0 when there is none or no network. */
static int32_t leader_target(const rr_server_group_t *g)
{
	int32_t leader = rr_consensus_leader_id(g->consensus);

	return g->srv->net != NULL && leader > 0 ? leader : 0;
}

int rr_srvlease_owner(const rr_server_group_t *g, uint32_t topic_id, const char *name,
                      uint32_t *node, uint64_t *session)
{
	const rr_lease_t *l = rr_lease_table_find(rr_apply_leases(g->replay.apply), topic_id, name);

	if (l == NULL) {
		return 0;
	}

	*node = l->owner_node;
	*session = l->owner_session;
	return 1;
}

/* Builds the frames of one type from this node to the leader, one frame for many rows. */
typedef struct builder {
	rr_server_group_t *g;
	uint8_t type;
	uint8_t op;
	int32_t to;
	uint32_t count;
	size_t len;
} builder_t;

static void b_init(builder_t *b, rr_server_group_t *g, uint8_t type, uint8_t op, int32_t to)
{
	b->g = g;
	b->type = type;
	b->op = op;
	b->to = to;
	b->count = 0;
	b->len = RR_LEASE_HEAD_BYTES;
}

static void b_flush(builder_t *b)
{
	if (b->count == 0) {
		return;
	}

	if (rr_lease_head_encode(b->op, b->count, b->g->srv->lease_buf) == RR_OK) {
		rr_status_t st = rr_net_peers_send_aux(b->g->srv->net, b->g->id, b->to, b->type,
		                                       b->g->srv->lease_buf, b->len);

		if (st != RR_OK) {
			RR_LOG_WARN("cannot send the leases to node %d, status %d", (int) b->to, (int) st);
		}
	}

	b->count = 0;
	b->len = RR_LEASE_HEAD_BYTES;
}

static void b_add(builder_t *b, uint32_t topic_id, const char *name, uint64_t session)
{
	rr_lease_row_t row;
	size_t n = 0;

	memset(&row, 0, sizeof(row));
	row.topic_id = topic_id;
	row.owner_node = self_id(b->g);
	row.owner_session = session;
	memcpy(row.name, name, strnlen(name, RR_TOPIC_NAME_MAX - 1));

	if (rr_lease_row_encode(b->op, &row, b->g->srv->lease_buf + b->len, LEASE_BUF_BYTES - b->len,
	                        &n) != RR_OK) {
		b_flush(b);

		if (rr_lease_row_encode(b->op, &row, b->g->srv->lease_buf + b->len,
		                        LEASE_BUF_BYTES - b->len, &n) != RR_OK) {
			return;
		}
	}

	b->len += n;
	b->count++;

	if (b->count == LEASE_ROWS_PER_FRAME) {
		b_flush(b);
	}
}

/* The owner left on its own: its cursor reached the leader first, so the hand-off needs no fence.
 */
static void note_released(rr_server_group_t *g, uint32_t topic_id, const char *name, uint32_t node,
                          uint64_t session)
{
	rr_status_t st = rr_standby_add(g->lease_released, topic_id, name, node, session);

	RR_UNUSED(st);
}

rr_status_t rr_srvlease_request(rr_server_group_t *g, uint32_t topic_id, const char *name,
                                uint64_t session)
{
	uint64_t next_seq = 0;

	if (!rr_topic_name_valid(name) || session == 0) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_apply_topic_next_seq(g->replay.apply, topic_id, &next_seq);

	if (st != RR_OK) {
		return st;
	}

	st = rr_standby_add(g->lease_local, topic_id, name, self_id(g), session);

	if (st != RR_OK) {
		return st;
	}

	if (rr_consensus_is_leader(g->consensus)) {
		g->lease_dirty = true;
		return rr_standby_add(g->lease_registry, topic_id, name, self_id(g), session);
	}

	/* Tell the leader now. The refresh sends it again, so a lost frame heals. */
	int32_t to = leader_target(g);

	if (to > 0) {
		builder_t b;

		b_init(&b, g, RR_NET_FRAME_LEASE_REQUEST, RR_LEASE_OP_ASSIGN, to);
		b_add(&b, topic_id, name, session);
		b_flush(&b);
	}

	return RR_OK;
}

rr_status_t rr_srvlease_release(rr_server_group_t *g, uint32_t topic_id, const char *name,
                                uint64_t session)
{
	rr_status_t st = rr_standby_remove(g->lease_local, topic_id, name, self_id(g), session);

	if (st != RR_OK) {
		return st;
	}

	/* The cursor flush of this tick goes out before the release, on the same link. */
	rr_srvcur_expedite(g);

	if (rr_consensus_is_leader(g->consensus)) {
		st = rr_standby_remove(g->lease_registry, topic_id, name, self_id(g), session);
		note_released(g, topic_id, name, self_id(g), session);
		g->lease_dirty = true;
		return st == RR_ERR_NOT_FOUND ? RR_OK : st;
	}

	if (g->lease_rel_count >= LEASE_RELEASE_MAX) {
		return RR_ERR_LIMIT;
	}

	if (g->lease_rel_count == g->lease_rel_cap) {
		size_t cap = g->lease_rel_cap == 0 ? 16u : g->lease_rel_cap * 2u;
		rr_lease_rel_t *p = rr_realloc(RR_MEM_DELIVERY, g->lease_rel, cap * sizeof(*p));

		if (p == NULL) {
			return RR_ERR_NOMEM;
		}

		g->lease_rel = p;
		g->lease_rel_cap = cap;
	}

	rr_lease_rel_t *r = &g->lease_rel[g->lease_rel_count++];

	memset(r, 0, sizeof(*r));
	r->topic_id = topic_id;
	r->session = session;
	r->sends_left = LEASE_RELEASE_SENDS;
	r->fresh = true;
	memcpy(r->name, name, strnlen(name, RR_TOPIC_NAME_MAX - 1));
	return RR_OK;
}

static rr_status_t fill_entry(void *ctx, uint8_t *out, size_t len)
{
	memcpy(out, ctx, len);
	return RR_OK;
}

/* Build and propose one entry of rows. *rows is the count in buf, *len the bytes. */
typedef struct entry_builder {
	rr_server_group_t *g;
	uint8_t op;
	uint32_t count;
	size_t len;
} entry_builder_t;

static bool e_add(entry_builder_t *e, const rr_lease_row_t *row)
{
	size_t n = 0;

	if (e->count == RR_LEASE_ROWS_PER_ENTRY_MAX ||
	    rr_lease_row_encode(e->op, row, e->g->srv->lease_buf + e->len, LEASE_BUF_BYTES - e->len,
	                        &n) != RR_OK) {
		return false;
	}

	e->len += n;
	e->count++;
	return true;
}

static void e_propose(entry_builder_t *e)
{
	rr_server_group_t *g = e->g;

	if (e->count == 0 || rr_lease_head_encode(e->op, e->count, g->srv->lease_buf) != RR_OK) {
		return;
	}

	rr_status_t st = rr_consensus_propose(g->consensus, RR_TXLOG_LEASE, e->len, fill_entry,
	                                      g->srv->lease_buf, &g->lease_index);

	if (st != RR_OK) {
		RR_LOG_WARN("cannot propose the leases, status %d (ack_flush_interval = %llu ms)", (int) st,
		            (unsigned long long) g->srv->cfg.global.ack_flush_interval_ms);
	}

	/* More rows may wait: look again at the next tick. */
	g->lease_dirty = true;
}

/* An owner on another node that did not release may still send acks: its hand-off fences them. */
static bool unreleased_elsewhere(const rr_server_group_t *g, const rr_lease_t *owner)
{
	return owner->owner_node != self_id(g) &&
	       !rr_standby_contains(g->lease_released, owner->topic_id, owner->name, owner->owner_node,
	                            owner->owner_session);
}

/* The ASSIGN rows: a subscription with no owner, or whose owner left, goes to its oldest standby.
 */
static void assign_rows(rr_server_group_t *g, bool grace)
{
	entry_builder_t e = {g, RR_LEASE_OP_ASSIGN, 0, RR_LEASE_HEAD_BYTES};
	size_t n = rr_standby_count(g->lease_registry);
	uint64_t next_seq = 0;

	for (size_t i = 0; i < n;) {
		const rr_standby_t *first = rr_standby_at(g->lease_registry, i);
		uint32_t topic_id = first->topic_id;
		const char *name = first->name;
		const rr_lease_t *owner =
		    rr_lease_table_find(rr_apply_leases(g->replay.apply), topic_id, name);
		bool move = owner == NULL;

		/* Grace waits for a silent owner. No wait for an owner that released or is this node. */
		if (owner != NULL && (!grace || owner->owner_node == self_id(g) ||
		                      rr_standby_contains(g->lease_released, topic_id, name,
		                                          owner->owner_node, owner->owner_session))) {
			move = !rr_standby_contains(g->lease_registry, topic_id, name, owner->owner_node,
			                            owner->owner_session);
		}

		if (move && rr_apply_topic_next_seq(g->replay.apply, topic_id, &next_seq) == RR_OK &&
		    rr_srvcur_stream_quiet(g, topic_id, name)) {
			rr_lease_row_t row;

			memset(&row, 0, sizeof(row));
			row.topic_id = topic_id;
			row.owner_node = first->node;
			row.owner_session = first->session;
			memcpy(row.name, name, strnlen(name, RR_TOPIC_NAME_MAX - 1));

			if (owner != NULL && unreleased_elsewhere(g, owner)) {
				uint64_t value = 0;

				row.fence = 1;
				rr_srvcur_get(g, topic_id, name, 1, &row.expected_generation, &value);
			}

			if (!e_add(&e, &row)) {
				break;
			}
		}

		/* Skip the rest of the subscription: its entries are together. */
		while (i < n && rr_standby_at(g->lease_registry, i)->topic_id == topic_id &&
		       strcmp(rr_standby_at(g->lease_registry, i)->name, name) == 0) {
			i++;
		}
	}

	e_propose(&e);
}

/* The RELEASE rows: a lease whose subscription has no standby left is cleared. */
static void release_rows(rr_server_group_t *g)
{
	entry_builder_t e = {g, RR_LEASE_OP_RELEASE, 0, RR_LEASE_HEAD_BYTES};
	const rr_lease_table_t *t = rr_apply_leases(g->replay.apply);

	for (size_t i = 0; i < rr_lease_table_count(t); i++) {
		const rr_lease_t *l = rr_lease_table_row(t, i);

		if (rr_standby_first(g->lease_registry, l->topic_id, l->name) != NULL ||
		    !rr_srvcur_stream_quiet(g, l->topic_id, l->name)) {
			continue;
		}

		rr_lease_row_t row;

		memset(&row, 0, sizeof(row));
		row.topic_id = l->topic_id;
		row.owner_node = l->owner_node;
		row.owner_session = l->owner_session;
		memcpy(row.name, l->name, strnlen(l->name, RR_TOPIC_NAME_MAX - 1));

		if (unreleased_elsewhere(g, l)) {
			uint64_t value = 0;

			row.fence = 1;
			rr_srvcur_get(g, l->topic_id, l->name, 1, &row.expected_generation, &value);
		}

		if (!e_add(&e, &row)) {
			break;
		}
	}

	e_propose(&e);
}

static uint64_t timeout_us(const rr_server_group_t *g)
{
	return g->srv->cfg.global.owner_timeout_ms * 1000ull;
}

/* A consumer of another node that has not refreshed for owner_timeout and the margin is gone. */
static void expire_standbys(rr_server_group_t *g, uint64_t now)
{
	uint64_t limit = timeout_us(g) + 2u * interval_us(g);

	for (size_t i = 0; i < rr_standby_count(g->lease_registry);) {
		const rr_standby_t *s = rr_standby_at(g->lease_registry, i);

		if (s->node == self_id(g) || now - s->seen_us <= limit) {
			i++;
			continue;
		}

		rr_standby_t gone = *s;

		RR_LOG_WARN("a consumer of node %u is dropped, no refresh (owner_timeout = %llu ms)",
		            (unsigned) gone.node, (unsigned long long) g->srv->cfg.global.owner_timeout_ms);
		rr_status_t st =
		    rr_standby_remove(g->lease_registry, gone.topic_id, gone.name, gone.node, gone.session);

		RR_UNUSED(st);
	}
}

/* Forget a release once the lease names another owner: the list stays short. */
static void prune_released(rr_server_group_t *g)
{
	for (size_t i = 0; i < rr_standby_count(g->lease_released);) {
		const rr_standby_t *s = rr_standby_at(g->lease_released, i);
		const rr_lease_t *l =
		    rr_lease_table_find(rr_apply_leases(g->replay.apply), s->topic_id, s->name);

		if (l != NULL && l->owner_node == s->node && l->owner_session == s->session) {
			i++;
			continue;
		}

		rr_standby_t gone = *s;
		rr_status_t st =
		    rr_standby_remove(g->lease_released, gone.topic_id, gone.name, gone.node, gone.session);

		RR_UNUSED(st);
	}
}

static void leader_work(rr_server_group_t *g, uint64_t now)
{
	/* One lease entry in flight: the next one waits until it is applied. */
	if (g->lease_index > rr_consensus_applied_index(g->consensus) ||
	    rr_server_queue_room(g->srv) == 0) {
		return;
	}

	bool grace = now < g->lease_leader_us + timeout_us(g);
	uint64_t before = g->lease_index;

	if (!grace) {
		expire_standbys(g, now);
	}

	prune_released(g);

	assign_rows(g, grace);

	if (g->lease_index == before && !grace) {
		release_rows(g);
	}
}

/* A node that just became leader keeps its own consumers and waits to hear from the others. */
static void become_leader(rr_server_group_t *g, uint64_t now)
{
	g->lease_leader_us = now;
	rr_standby_clear(g->lease_registry);
	rr_standby_clear(g->lease_released);

	for (size_t i = 0; i < rr_standby_count(g->lease_local); i++) {
		const rr_standby_t *s = rr_standby_at(g->lease_local, i);
		rr_status_t st =
		    rr_standby_add(g->lease_registry, s->topic_id, s->name, s->node, s->session);

		RR_UNUSED(st);
	}

	/* The releases that were queued for a leader that this node now is have no one to go to. */
	g->lease_rel_count = 0;
	g->lease_dirty = true;
}

/* A follower sends its consumers and its releases to the leader. */
static void follower_send(rr_server_group_t *g, bool refresh)
{
	int32_t to = leader_target(g);

	if (to <= 0) {
		return;
	}

	/* A fenced node stays silent about its consumers, so the leader can replace them. */
	if (refresh && !g->lease_fenced) {
		builder_t b;

		b_init(&b, g, RR_NET_FRAME_LEASE_REQUEST, RR_LEASE_OP_ASSIGN, to);

		for (size_t i = 0; i < rr_standby_count(g->lease_local); i++) {
			const rr_standby_t *s = rr_standby_at(g->lease_local, i);

			b_add(&b, s->topic_id, s->name, s->session);
		}

		b_flush(&b);
	}

	builder_t r;
	size_t keep = 0;

	b_init(&r, g, RR_NET_FRAME_LEASE_RELEASE, RR_LEASE_OP_RELEASE, to);

	for (size_t i = 0; i < g->lease_rel_count; i++) {
		rr_lease_rel_t *rel = &g->lease_rel[i];

		if (rel->fresh || refresh) {
			b_add(&r, rel->topic_id, rel->name, rel->session);
			rel->fresh = false;
			rel->sends_left--;
		}

		if (rel->sends_left > 0) {
			g->lease_rel[keep++] = *rel;
		}
	}

	g->lease_rel_count = keep;
	b_flush(&r);
}

void rr_srvlease_tick(rr_server_group_t *g)
{
	uint64_t now = 0;

	if (rr_srvclock_us(&now) != RR_OK) {
		return;
	}

	bool refresh = now - g->lease_flush_us >= interval_us(g);

	if (refresh) {
		g->lease_flush_us = now;
	}

	if (rr_consensus_is_leader(g->consensus)) {
		if (g->lease_leader_us == 0) {
			become_leader(g, now);
		}

		if (g->lease_dirty || refresh) {
			g->lease_dirty = false;
			leader_work(g, now);
		}

		return;
	}

	if (g->lease_leader_us != 0) {
		g->lease_leader_us = 0;
		rr_standby_clear(g->lease_registry);
		rr_standby_clear(g->lease_released);
	}

	follower_send(g, refresh);
}

rr_status_t rr_srvlease_on_frame(void *ctx, int32_t from, uint8_t type, const uint8_t *body,
                                 size_t len)
{
	rr_server_group_t *g = ctx;
	uint8_t want = type == RR_NET_FRAME_LEASE_REQUEST ? RR_LEASE_OP_ASSIGN : RR_LEASE_OP_RELEASE;
	rr_lease_reader_t r;
	rr_lease_row_t row;

	if ((type != RR_NET_FRAME_LEASE_REQUEST && type != RR_NET_FRAME_LEASE_RELEASE) ||
	    rr_lease_reader_open(body, len, &r) != RR_OK || r.op != want) {
		RR_LOG_WARN("node %d sent a bad lease frame", (int) from);
		return RR_ERR_INVALID;
	}

	/* A node may name only itself. Check every row first: a bad frame adds nothing. */
	rr_lease_reader_t scan = r;

	for (uint32_t i = 0; i < scan.count; i++) {
		if (rr_lease_reader_next(&scan, &row) != RR_OK || (int32_t) row.owner_node != from) {
			RR_LOG_WARN("node %d sent a bad lease frame", (int) from);
			return RR_ERR_INVALID;
		}
	}

	if (rr_lease_reader_finish(&scan) != RR_OK) {
		RR_LOG_WARN("node %d sent a bad lease frame", (int) from);
		return RR_ERR_INVALID;
	}

	/* A node that is not the leader drops the frame: the sender sends it again to the leader. */
	if (!rr_consensus_is_leader(g->consensus)) {
		return RR_OK;
	}

	for (uint32_t i = 0; i < r.count; i++) {
		if (rr_lease_reader_next(&r, &row) != RR_OK) {
			return RR_ERR_INVALID;
		}

		if (type == RR_NET_FRAME_LEASE_REQUEST) {
			rr_status_t st = rr_standby_add(g->lease_registry, row.topic_id, row.name,
			                                row.owner_node, row.owner_session);

			if (st == RR_ERR_NOMEM) {
				return st;
			}

			uint64_t now = 0;

			if (rr_srvclock_us(&now) == RR_OK) {
				st = rr_standby_touch(g->lease_registry, row.topic_id, row.name, row.owner_node,
				                      row.owner_session, now);
				RR_UNUSED(st);
			}
		} else {
			note_released(g, row.topic_id, row.name, row.owner_node, row.owner_session);
			rr_status_t st = rr_standby_remove(g->lease_registry, row.topic_id, row.name,
			                                   row.owner_node, row.owner_session);

			RR_UNUSED(st);
		}
	}

	g->lease_dirty = true;
	return RR_OK;
}

int rr_server_lease_owner(const rr_server_t *srv, uint32_t group_id, uint32_t topic_id,
                          const char *name, uint32_t *node, uint64_t *session)
{
	const rr_server_group_t *g = rr_server_group_find_data_const(srv, group_id);

	return g != NULL ? rr_srvlease_owner(g, topic_id, name, node, session) : 0;
}

rr_status_t rr_server_lease_request(rr_server_t *srv, uint32_t group_id, uint32_t topic_id,
                                    const char *name, uint64_t session)
{
	rr_server_group_t *g = rr_server_group_find_data(srv, group_id);

	if (g == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	return rr_srvlease_request(g, topic_id, name, session);
}

rr_status_t rr_server_lease_release(rr_server_t *srv, uint32_t group_id, uint32_t topic_id,
                                    const char *name, uint64_t session)
{
	rr_server_group_t *g = rr_server_group_find_data(srv, group_id);

	if (g == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	return rr_srvlease_release(g, topic_id, name, session);
}

size_t rr_server_lease_standbys(const rr_server_t *srv, uint32_t group_id)
{
	const rr_server_group_t *g = rr_server_group_find_data_const(srv, group_id);

	return g != NULL ? rr_standby_count(g->lease_registry) : 0;
}

int rr_server_lease_fenced(const rr_server_t *srv, uint32_t group_id)
{
	const rr_server_group_t *g = rr_server_group_find_data_const(srv, group_id);

	return g != NULL && g->lease_fenced ? 1 : 0;
}

#ifdef RR_TEST_HOOKS
void rr_server_test_owner_timeout(rr_server_t *srv, uint64_t ms)
{
	srv->cfg.global.owner_timeout_ms = ms;
}
#endif
