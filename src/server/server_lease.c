#include <stdbool.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/lease.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/clock.h"
#include "ratchet/server/server.h"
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

rr_status_t rr_srvlease_init(struct rr_server *srv)
{
	rr_status_t st = rr_standby_create(&srv->lease_local);

	if (st == RR_OK) {
		st = rr_standby_create(&srv->lease_registry);
	}

	if (st == RR_OK) {
		st = rr_standby_create(&srv->lease_released);
	}

	if (st == RR_OK) {
		srv->lease_buf = rr_alloc(RR_MEM_DELIVERY, LEASE_BUF_BYTES);
		st = srv->lease_buf == NULL ? RR_ERR_NOMEM : RR_OK;
	}

	return st;
}

void rr_srvlease_destroy(struct rr_server *srv)
{
	rr_standby_destroy(srv->lease_local);
	rr_standby_destroy(srv->lease_registry);
	rr_standby_destroy(srv->lease_released);
	rr_free(srv->lease_buf);
	rr_free(srv->lease_rel);
	srv->lease_local = NULL;
	srv->lease_registry = NULL;
	srv->lease_released = NULL;
	srv->lease_buf = NULL;
	srv->lease_rel = NULL;
	srv->lease_rel_count = 0;
	srv->lease_rel_cap = 0;
}

static uint32_t self_id(const struct rr_server *srv)
{
	return srv->cfg.global.node_id;
}

static uint64_t interval_us(const struct rr_server *srv)
{
	uint64_t ms = srv->cfg.global.ack_flush_interval_ms;

	return (ms > LEASE_REFRESH_MAX_MS ? LEASE_REFRESH_MAX_MS : ms) * 1000ull;
}

/* The leader that a follower sends to, or 0 when there is none or no network. */
static int32_t leader_target(const struct rr_server *srv)
{
	int32_t leader = rr_consensus_leader_id(srv->data.consensus);

	return srv->net != NULL && leader > 0 ? leader : 0;
}

int rr_server_lease_owner(const rr_server_t *srv, uint32_t topic_id, const char *name,
                          uint32_t *node, uint64_t *session)
{
	const rr_lease_t *l =
	    rr_lease_table_find(rr_apply_leases(srv->data.replay.apply), topic_id, name);

	if (l == NULL) {
		return 0;
	}

	*node = l->owner_node;
	*session = l->owner_session;
	return 1;
}

size_t rr_server_lease_standbys(const rr_server_t *srv)
{
	return rr_standby_count(srv->lease_registry);
}

int rr_server_lease_fenced(const rr_server_t *srv)
{
	return srv->lease_fenced ? 1 : 0;
}

/* Builds the frames of one type from this node to the leader, one frame for many rows. */
typedef struct builder {
	struct rr_server *srv;
	uint8_t type;
	uint8_t op;
	int32_t to;
	uint32_t count;
	size_t len;
} builder_t;

static void b_init(builder_t *b, struct rr_server *srv, uint8_t type, uint8_t op, int32_t to)
{
	b->srv = srv;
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

	if (rr_lease_head_encode(b->op, b->count, b->srv->lease_buf) == RR_OK) {
		rr_status_t st = rr_net_peers_send_aux(b->srv->net, RR_SERVER_GROUP_ID, b->to, b->type,
		                                       b->srv->lease_buf, b->len);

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
	row.owner_node = self_id(b->srv);
	row.owner_session = session;
	memcpy(row.name, name, strnlen(name, RR_TOPIC_NAME_MAX - 1));

	if (rr_lease_row_encode(b->op, &row, b->srv->lease_buf + b->len, LEASE_BUF_BYTES - b->len,
	                        &n) != RR_OK) {
		b_flush(b);

		if (rr_lease_row_encode(b->op, &row, b->srv->lease_buf + b->len, LEASE_BUF_BYTES - b->len,
		                        &n) != RR_OK) {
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
static void note_released(struct rr_server *srv, uint32_t topic_id, const char *name, uint32_t node,
                          uint64_t session)
{
	rr_status_t st = rr_standby_add(srv->lease_released, topic_id, name, node, session);

	RR_UNUSED(st);
}

rr_status_t rr_server_lease_request(rr_server_t *srv, uint32_t topic_id, const char *name,
                                    uint64_t session)
{
	uint64_t next_seq = 0;

	if (!rr_topic_name_valid(name) || session == 0) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_apply_topic_next_seq(srv->data.replay.apply, topic_id, &next_seq);

	if (st != RR_OK) {
		return st;
	}

	st = rr_standby_add(srv->lease_local, topic_id, name, self_id(srv), session);

	if (st != RR_OK) {
		return st;
	}

	if (rr_consensus_is_leader(srv->data.consensus)) {
		srv->lease_dirty = true;
		return rr_standby_add(srv->lease_registry, topic_id, name, self_id(srv), session);
	}

	/* Tell the leader now. The refresh sends it again, so a lost frame heals. */
	int32_t to = leader_target(srv);

	if (to > 0) {
		builder_t b;

		b_init(&b, srv, RR_NET_FRAME_LEASE_REQUEST, RR_LEASE_OP_ASSIGN, to);
		b_add(&b, topic_id, name, session);
		b_flush(&b);
	}

	return RR_OK;
}

rr_status_t rr_server_lease_release(rr_server_t *srv, uint32_t topic_id, const char *name,
                                    uint64_t session)
{
	rr_status_t st = rr_standby_remove(srv->lease_local, topic_id, name, self_id(srv), session);

	if (st != RR_OK) {
		return st;
	}

	/* The cursor flush of this tick goes out before the release, on the same link. */
	rr_srvcur_expedite(srv);

	if (rr_consensus_is_leader(srv->data.consensus)) {
		st = rr_standby_remove(srv->lease_registry, topic_id, name, self_id(srv), session);
		note_released(srv, topic_id, name, self_id(srv), session);
		srv->lease_dirty = true;
		return st == RR_ERR_NOT_FOUND ? RR_OK : st;
	}

	if (srv->lease_rel_count >= LEASE_RELEASE_MAX) {
		return RR_ERR_LIMIT;
	}

	if (srv->lease_rel_count == srv->lease_rel_cap) {
		size_t cap = srv->lease_rel_cap == 0 ? 16u : srv->lease_rel_cap * 2u;
		rr_lease_rel_t *p = rr_realloc(RR_MEM_DELIVERY, srv->lease_rel, cap * sizeof(*p));

		if (p == NULL) {
			return RR_ERR_NOMEM;
		}

		srv->lease_rel = p;
		srv->lease_rel_cap = cap;
	}

	rr_lease_rel_t *r = &srv->lease_rel[srv->lease_rel_count++];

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
	struct rr_server *srv;
	uint8_t op;
	uint32_t count;
	size_t len;
} entry_builder_t;

static bool e_add(entry_builder_t *e, const rr_lease_row_t *row)
{
	size_t n = 0;

	if (e->count == RR_LEASE_ROWS_PER_ENTRY_MAX ||
	    rr_lease_row_encode(e->op, row, e->srv->lease_buf + e->len, LEASE_BUF_BYTES - e->len, &n) !=
	        RR_OK) {
		return false;
	}

	e->len += n;
	e->count++;
	return true;
}

static void e_propose(entry_builder_t *e)
{
	struct rr_server *srv = e->srv;

	if (e->count == 0 || rr_lease_head_encode(e->op, e->count, srv->lease_buf) != RR_OK) {
		return;
	}

	rr_status_t st = rr_consensus_propose(srv->data.consensus, RR_TXLOG_LEASE, e->len, fill_entry,
	                                      srv->lease_buf, &srv->lease_index);

	if (st != RR_OK) {
		RR_LOG_WARN("cannot propose the leases, status %d (ack_flush_interval = %llu ms)", (int) st,
		            (unsigned long long) srv->cfg.global.ack_flush_interval_ms);
	}

	/* More rows may wait: look again at the next tick. */
	srv->lease_dirty = true;
}

/* The ASSIGN rows: a subscription with no owner, or whose owner left, goes to its oldest standby.
 */
static void assign_rows(struct rr_server *srv, bool grace)
{
	entry_builder_t e = {srv, RR_LEASE_OP_ASSIGN, 0, RR_LEASE_HEAD_BYTES};
	size_t n = rr_standby_count(srv->lease_registry);
	uint64_t next_seq = 0;

	for (size_t i = 0; i < n;) {
		const rr_standby_t *first = rr_standby_at(srv->lease_registry, i);
		uint32_t topic_id = first->topic_id;
		const char *name = first->name;
		const rr_lease_t *owner =
		    rr_lease_table_find(rr_apply_leases(srv->data.replay.apply), topic_id, name);
		bool move = owner == NULL;

		/* Grace waits for a silent owner. No wait for an owner that released or is this node. */
		if (owner != NULL && (!grace || owner->owner_node == self_id(srv) ||
		                      rr_standby_contains(srv->lease_released, topic_id, name,
		                                          owner->owner_node, owner->owner_session))) {
			move = !rr_standby_contains(srv->lease_registry, topic_id, name, owner->owner_node,
			                            owner->owner_session);
		}

		if (move && rr_apply_topic_next_seq(srv->data.replay.apply, topic_id, &next_seq) == RR_OK &&
		    rr_srvcur_stream_quiet(srv, topic_id, name)) {
			rr_lease_row_t row;

			memset(&row, 0, sizeof(row));
			row.topic_id = topic_id;
			row.owner_node = first->node;
			row.owner_session = first->session;
			memcpy(row.name, name, strnlen(name, RR_TOPIC_NAME_MAX - 1));

			/* An owner on another node that did not release may still send acks: fence them out. */
			if (owner != NULL && owner->owner_node != self_id(srv) &&
			    !rr_standby_contains(srv->lease_released, topic_id, name, owner->owner_node,
			                         owner->owner_session)) {
				uint64_t value = 0;

				row.fence = 1;
				rr_server_cursor_get(srv, topic_id, name, 1, &row.expected_generation, &value);
			}

			if (!e_add(&e, &row)) {
				break;
			}
		}

		/* Skip the rest of the subscription: its entries are together. */
		while (i < n && rr_standby_at(srv->lease_registry, i)->topic_id == topic_id &&
		       strcmp(rr_standby_at(srv->lease_registry, i)->name, name) == 0) {
			i++;
		}
	}

	e_propose(&e);
}

/* The RELEASE rows: a lease whose subscription has no standby left is cleared. */
static void release_rows(struct rr_server *srv)
{
	entry_builder_t e = {srv, RR_LEASE_OP_RELEASE, 0, RR_LEASE_HEAD_BYTES};
	const rr_lease_table_t *t = rr_apply_leases(srv->data.replay.apply);

	for (size_t i = 0; i < rr_lease_table_count(t); i++) {
		const rr_lease_t *l = rr_lease_table_row(t, i);

		if (rr_standby_first(srv->lease_registry, l->topic_id, l->name) != NULL ||
		    !rr_srvcur_stream_quiet(srv, l->topic_id, l->name)) {
			continue;
		}

		rr_lease_row_t row;

		memset(&row, 0, sizeof(row));
		row.topic_id = l->topic_id;
		row.owner_node = l->owner_node;
		row.owner_session = l->owner_session;
		memcpy(row.name, l->name, strnlen(l->name, RR_TOPIC_NAME_MAX - 1));

		if (!e_add(&e, &row)) {
			break;
		}
	}

	e_propose(&e);
}

static uint64_t timeout_us(const struct rr_server *srv)
{
	return srv->cfg.global.owner_timeout_ms * 1000ull;
}

/* A consumer of another node that has not refreshed for owner_timeout and the margin is gone. */
static void expire_standbys(struct rr_server *srv, uint64_t now)
{
	uint64_t limit = timeout_us(srv) + 2u * interval_us(srv);

	for (size_t i = 0; i < rr_standby_count(srv->lease_registry);) {
		const rr_standby_t *s = rr_standby_at(srv->lease_registry, i);

		if (s->node == self_id(srv) || now - s->seen_us <= limit) {
			i++;
			continue;
		}

		rr_standby_t gone = *s;

		RR_LOG_WARN("a consumer of node %u is dropped, no refresh (owner_timeout = %llu ms)",
		            (unsigned) gone.node, (unsigned long long) srv->cfg.global.owner_timeout_ms);
		rr_status_t st = rr_standby_remove(srv->lease_registry, gone.topic_id, gone.name, gone.node,
		                                   gone.session);

		RR_UNUSED(st);
	}
}

/* Forget a release once the lease names another owner: the list stays short. */
static void prune_released(struct rr_server *srv)
{
	for (size_t i = 0; i < rr_standby_count(srv->lease_released);) {
		const rr_standby_t *s = rr_standby_at(srv->lease_released, i);
		const rr_lease_t *l =
		    rr_lease_table_find(rr_apply_leases(srv->data.replay.apply), s->topic_id, s->name);

		if (l != NULL && l->owner_node == s->node && l->owner_session == s->session) {
			i++;
			continue;
		}

		rr_standby_t gone = *s;
		rr_status_t st = rr_standby_remove(srv->lease_released, gone.topic_id, gone.name, gone.node,
		                                   gone.session);

		RR_UNUSED(st);
	}
}

static void leader_work(struct rr_server *srv, uint64_t now)
{
	/* One lease entry in flight: the next one waits until it is applied. */
	if (srv->lease_index > rr_consensus_applied_index(srv->data.consensus) ||
	    rr_server_queue_room(srv) == 0) {
		return;
	}

	bool grace = now < srv->lease_leader_us + timeout_us(srv);
	uint64_t before = srv->lease_index;

	if (!grace) {
		expire_standbys(srv, now);
	}

	prune_released(srv);

	assign_rows(srv, grace);

	if (srv->lease_index == before && !grace) {
		release_rows(srv);
	}
}

/* A node that just became leader keeps its own consumers and waits to hear from the others. */
static void become_leader(struct rr_server *srv, uint64_t now)
{
	srv->lease_leader_us = now;
	rr_standby_clear(srv->lease_registry);
	rr_standby_clear(srv->lease_released);

	for (size_t i = 0; i < rr_standby_count(srv->lease_local); i++) {
		const rr_standby_t *s = rr_standby_at(srv->lease_local, i);
		rr_status_t st =
		    rr_standby_add(srv->lease_registry, s->topic_id, s->name, s->node, s->session);

		RR_UNUSED(st);
	}

	/* The releases that were queued for a leader that this node now is have no one to go to. */
	srv->lease_rel_count = 0;
	srv->lease_dirty = true;
}

/* A follower sends its consumers and its releases to the leader. */
static void follower_send(struct rr_server *srv, bool refresh)
{
	int32_t to = leader_target(srv);

	if (to <= 0) {
		return;
	}

	/* A fenced node stays silent about its consumers, so the leader can replace them. */
	if (refresh && !srv->lease_fenced) {
		builder_t b;

		b_init(&b, srv, RR_NET_FRAME_LEASE_REQUEST, RR_LEASE_OP_ASSIGN, to);

		for (size_t i = 0; i < rr_standby_count(srv->lease_local); i++) {
			const rr_standby_t *s = rr_standby_at(srv->lease_local, i);

			b_add(&b, s->topic_id, s->name, s->session);
		}

		b_flush(&b);
	}

	builder_t r;
	size_t keep = 0;

	b_init(&r, srv, RR_NET_FRAME_LEASE_RELEASE, RR_LEASE_OP_RELEASE, to);

	for (size_t i = 0; i < srv->lease_rel_count; i++) {
		rr_lease_rel_t *rel = &srv->lease_rel[i];

		if (rel->fresh || refresh) {
			b_add(&r, rel->topic_id, rel->name, rel->session);
			rel->fresh = false;
			rel->sends_left--;
		}

		if (rel->sends_left > 0) {
			srv->lease_rel[keep++] = *rel;
		}
	}

	srv->lease_rel_count = keep;
	b_flush(&r);
}

void rr_srvlease_tick(struct rr_server *srv)
{
	uint64_t now = 0;

	if (rr_clock_monotonic_us(&now) != RR_OK) {
		return;
	}

	bool refresh = now - srv->lease_flush_us >= interval_us(srv);

	if (refresh) {
		srv->lease_flush_us = now;
	}

	if (rr_consensus_is_leader(srv->data.consensus)) {
		if (srv->lease_leader_us == 0) {
			become_leader(srv, now);
		}

		if (srv->lease_dirty || refresh) {
			srv->lease_dirty = false;
			leader_work(srv, now);
		}

		return;
	}

	if (srv->lease_leader_us != 0) {
		srv->lease_leader_us = 0;
		rr_standby_clear(srv->lease_registry);
		rr_standby_clear(srv->lease_released);
	}

	follower_send(srv, refresh);
}

rr_status_t rr_srvlease_on_frame(void *ctx, int32_t from, uint8_t type, const uint8_t *body,
                                 size_t len)
{
	struct rr_server *srv = ctx;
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
	if (!rr_consensus_is_leader(srv->data.consensus)) {
		return RR_OK;
	}

	for (uint32_t i = 0; i < r.count; i++) {
		if (rr_lease_reader_next(&r, &row) != RR_OK) {
			return RR_ERR_INVALID;
		}

		if (type == RR_NET_FRAME_LEASE_REQUEST) {
			rr_status_t st = rr_standby_add(srv->lease_registry, row.topic_id, row.name,
			                                row.owner_node, row.owner_session);

			if (st == RR_ERR_NOMEM) {
				return st;
			}

			uint64_t now = 0;

			if (rr_clock_monotonic_us(&now) == RR_OK) {
				st = rr_standby_touch(srv->lease_registry, row.topic_id, row.name, row.owner_node,
				                      row.owner_session, now);
				RR_UNUSED(st);
			}
		} else {
			note_released(srv, row.topic_id, row.name, row.owner_node, row.owner_session);
			rr_status_t st = rr_standby_remove(srv->lease_registry, row.topic_id, row.name,
			                                   row.owner_node, row.owner_session);

			RR_UNUSED(st);
		}
	}

	srv->lease_dirty = true;
	return RR_OK;
}
