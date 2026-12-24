/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/limits.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/config_payload.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/platform/cond.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/server/snapshot.h"
#include "server_client_internal.h"
#include "server_clock_internal.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

#define SNAP_RETRY_US (5u * 1000000u)

#define READ_BUF_MIN 4096u
#define READ_ENTRY_HDR 13u /* the packed header of an entry, see txn/flusher_range.c */
#define READ_BUF_MAX (RR_TXN_ENTRY_MAX_BYTES + READ_ENTRY_HDR)
#define SLOT_WAIT_MS 2u
#define SLOT_WAIT_TRIES 2500u /* about 5 s */

/* Runs on the flusher thread, after the synced index is published. The flusher logs a failure. */
static void on_flushed(rr_flush_req_t *req, rr_status_t st)
{
	rr_server_group_t *g = req->ctx;
	struct rr_server *srv = g->srv;

	if (st == RR_ERR_NOSPACE) {
		uint64_t from = atomic_load_explicit(&g->give_from, memory_order_relaxed);

		if (from == 0 || req->expected_index < from) {
			atomic_store_explicit(&g->give_term, req->term, memory_order_relaxed);
			atomic_store_explicit(&g->give_from, req->expected_index, memory_order_relaxed);
		}
	}

	uint64_t answered = atomic_load_explicit(&g->writes_answered, memory_order_relaxed);

	atomic_store_explicit(&g->writes_answered, answered + 1u, memory_order_release);
	rr_pool_put_remote(srv->reqs, req);
	rr_server_wake(srv);
}

/* The writer is behind: wait for it to hand a request back. NULL with *st set when none came. */
static rr_flush_req_t *get_req_wait(rr_server_group_t *g, uint64_t index, rr_status_t *st)
{
	struct rr_server *srv = g->srv;
	rr_flush_req_t *req = NULL;

	*st = index > 1 ? rr_flusher_wait_synced(g->flusher, index - 1) : RR_OK;

	if (*st != RR_OK) {
		return NULL;
	}

	*st = RR_ERR_NOMEM;

	for (unsigned i = 0; i < SLOT_WAIT_TRIES && req == NULL; i++) {
		req = rr_pool_get(srv->reqs);

		if (req == NULL && rr_mutex_lock(&srv->wake_mu) == RR_OK) {
			rr_status_t ws = rr_cond_timedwait(&srv->wake_cv, &srv->wake_mu, SLOT_WAIT_MS);

			RR_UNUSED(ws);
			ws = rr_mutex_unlock(&srv->wake_mu);
			RR_UNUSED(ws);
		}
	}

	return req;
}

static rr_status_t ops_write(void *ctx, const rr_consensus_entry_t *e)
{
	rr_server_group_t *g = ctx;
	struct rr_server *srv = g->srv;

	rr_srvgroup_stamp_seen(g, e->kind, e->payload, e->payload_len);

	/* One pool serves every group; a given-back append must come before any later one. */
	if (rr_flusher_full(g->flusher) ||
	    atomic_load_explicit(&g->give_from, memory_order_relaxed) != 0) {
		return RR_ERR_NOSPACE;
	}

	rr_status_t st = RR_OK;
	rr_flush_req_t *req = rr_pool_get(srv->reqs);

	if (req == NULL) {
		req = get_req_wait(g, e->index, &st);
	}

	if (req == NULL) {
		return st;
	}

	req->op = RR_FLUSH_APPEND;
	req->kind = e->kind;
	req->ext_role = rr_hooks_active() ? (uint8_t) rr_srvext_role(g) : 0u;
	req->term = e->term;
	req->payload = e->payload;
	req->payload_len = e->payload_len;
	req->expected_index = e->index;
	req->done = on_flushed;
	req->ctx = g;

	st = rr_flusher_submit(g->flusher, req);

	if (st != RR_OK) {
		rr_pool_put(srv->reqs, req);
	} else {
		g->writes_sent++;
	}

	return st;
}

static rr_status_t ops_wait_synced(void *ctx, uint64_t index)
{
	rr_server_group_t *g = ctx;

	return rr_flusher_wait_synced(g->flusher, index);
}

static uint64_t ops_synced_index(void *ctx)
{
	rr_server_group_t *g = ctx;

	return rr_flusher_synced_index(g->flusher);
}

/* These commit only in the cluster group. TOPIC_EXT commits there, and the data group follows. */
static bool cluster_only_kind(int kind)
{
	return kind == RR_TXLOG_TOPIC_CREATE || kind == RR_TXLOG_TOPIC_ALTER ||
	       kind == RR_TXLOG_TOPIC_DROP || kind == RR_TXLOG_EXT_FILE || kind == RR_TXLOG_ACL ||
	       kind == RR_TXLOG_GROUP_SET || kind == RR_TXLOG_FOUNDING_LIST;
}

static rr_status_t ops_apply(void *ctx, const rr_consensus_entry_t *e, bool may_keep, bool *kept)
{
	rr_server_group_t *g = ctx;
	rr_txlog_entry_t te = {0};

	if (cluster_only_kind(e->kind)) {
		RR_LOG_ERROR("the data group refuses an entry kind (kind = %d, index = %llu)",
		             (int) e->kind, (unsigned long long) e->index);

		return RR_ERR_INVALID;
	}

	te.index = e->index;
	te.term = e->term;
	te.kind = e->kind;
	te.group_id = g->id;
	te.payload = e->payload;
	te.payload_len = e->payload_len;

	if (e->kind == RR_TXLOG_CONFIG) {
		rr_config_change_t ch;
		rr_status_t st = rr_config_payload_decode(e->payload, e->payload_len, &ch);

		if (st != RR_OK) {
			return st;
		}

		g->members_index = ch.follows;
	}

	rr_srvext_apply_role(g);
	return rr_apply_entry_keep(g->replay.apply, &te, may_keep, kept);
}

static void end_hold(rr_server_group_t *g)
{
	bool stuck = g->attach_stuck;

	g->attach_hold = false;
	g->attach_stuck = false;
	g->attach_hold_since_us = 0;
	g->attach_hold_warn_us = 0;
	g->attach_hold_tomb = 0;

	if (stuck) {
		rr_server_ext_sync(g);
	}
}

/* An attach waits while a tombstone has its name: a new topic would open in the dropped folder. */
static bool ops_apply_ready(void *ctx, const rr_consensus_entry_t *e)
{
	rr_server_group_t *g = ctx;

	if (e->kind != RR_TXLOG_TOPIC_ATTACH) {
		if (g->attach_hold) {
			RR_LOG_WARN("the held topic attach is no longer the next entry (group = %u, index = "
			            "%llu)",
			            (unsigned) g->id, (unsigned long long) e->index);
			end_hold(g);
		}

		return true;
	}

	rr_topic_def_t def;

	/* The apply reports it as corrupt. */
	if (rr_topic_attach_decode(e->payload, e->payload_len, &def) != RR_OK) {
		return true;
	}

	uint64_t now = 0;

	if (!rr_srvtomb_blocks(g, def.name)) {
		if (g->attach_hold) {
			uint64_t held = rr_srvclock_us(&now) == RR_OK ? now - g->attach_hold_since_us : 0;

			RR_LOG_INFO("the files of its dropped namesake are deleted: the new topic opens after "
			            "%llu ms (group = %u, topic = %s)",
			            (unsigned long long) (held / 1000u), (unsigned) g->id, def.name);
			end_hold(g);
		}

		return true;
	}

	if (g->attach_hold) {
		return false;
	}

	uint32_t dropped = 0;

	for (size_t i = 0; i < g->tomb_count; i++) {
		if (strcmp(g->tombs[i].name, def.name) == 0) {
			dropped = g->tombs[i].topic_id;
		}
	}

	if (rr_srvclock_us(&now) != RR_OK) {
		now = 0;
	}

	g->attach_hold = true;
	g->attach_hold_since_us = now;
	g->attach_hold_warn_us = now;
	g->attach_hold_tomb = dropped;
	g->ckpt_now = true;
	RR_LOG_INFO("a new topic waits until the files of its dropped namesake are deleted (group = "
	            "%u, topic = %s, dropped topic_id = %u)",
	            (unsigned) g->id, def.name, (unsigned) dropped);
	return false;
}

/* The cluster group applies only these kinds: it holds no messages. */
static rr_status_t ops_apply_cluster(void *ctx, const rr_consensus_entry_t *e, bool may_keep,
                                     bool *kept)
{
	rr_server_group_t *g = ctx;
	rr_txlog_entry_t te = {0};
	rr_status_t st;

	RR_UNUSED(may_keep);
	*kept = false;

	if (e->kind != RR_TXLOG_NOOP && e->kind != RR_TXLOG_CONFIG && e->kind != RR_TXLOG_SETTING &&
	    e->kind != RR_TXLOG_TOPIC_EXT && !cluster_only_kind(e->kind)) {
		RR_LOG_ERROR("the cluster group refuses an entry kind (kind = %d, index = %llu)",
		             (int) e->kind, (unsigned long long) e->index);

		return RR_ERR_INVALID;
	}

	te.index = e->index;
	te.term = e->term;
	te.kind = e->kind;
	te.group_id = g->id;
	te.payload = e->payload;
	te.payload_len = e->payload_len;

	size_t groups = rr_apply_group_count(g->replay.apply);

	rr_srvext_apply_role(g);
	st = rr_apply_entry(g->replay.apply, &te);

	if (st == RR_OK && rr_apply_group_count(g->replay.apply) > groups) {
		st =
		    rr_server_group_found(g->srv, rr_apply_group_at(g->replay.apply, groups)->id, te.index);
	}

	/* The default group's row is there from the start: it takes its members at the founding. */
	if (st == RR_OK && te.kind == RR_TXLOG_FOUNDING_LIST &&
	    rr_apply_founded_index(g->replay.apply) == te.index) {
		st = rr_server_group_found(g->srv, RR_GROUP_DEFAULT_ID, te.index);
	}

	if (st == RR_OK && te.kind == RR_TXLOG_CONFIG) {
		g->members_index = te.index;
	}

	if (st == RR_OK && te.kind == RR_TXLOG_SETTING) {
		st = rr_server_settings_apply(g->srv, te.payload, te.payload_len);
	}

	if (st == RR_OK && te.kind == RR_TXLOG_EXT_FILE) {
		for (rr_server_group_t *d = g->srv->groups; d != NULL; d = d->next) {
			rr_apply_ext_retry(d->replay.apply);
		}
	}

	return st;
}

static bool in_config(const rr_server_group_t *g, int32_t id)
{
	rr_consensus_member_t m[RR_CONSENSUS_MEMBERS_MAX];
	size_t n =
	    g->consensus != NULL ? rr_consensus_members(g->consensus, m, RR_CONSENSUS_MEMBERS_MAX) : 0;

	n = n > RR_CONSENSUS_MEMBERS_MAX ? RR_CONSENSUS_MEMBERS_MAX : n;

	for (size_t i = 0; i < n; i++) {
		if (m[i].id == id) {
			return true;
		}
	}

	return false;
}

/* The groups share one link per node: it stays while another group still has the node. */
static bool linked_elsewhere(const struct rr_server *srv, const rr_server_group_t *g, int32_t id)
{
	if (g != &srv->cluster && in_config(&srv->cluster, id)) {
		return true;
	}

	for (const rr_server_group_t *d = srv->groups; d != NULL; d = d->next) {
		if (d != g && in_config(d, id)) {
			return true;
		}
	}

	return false;
}

/* A node came or went. Runs on the Raft thread, from inside consensus. */
static void ops_member_event(void *ctx, int added, const rr_consensus_member_t *m)
{
	rr_server_group_t *g = ctx;
	struct rr_server *srv = g->srv;

	if (!added) {
		if (srv->net != NULL && !linked_elsewhere(srv, g, m->id)) {
			rr_status_t st = rr_net_peers_remove(srv->net, m->id);

			RR_UNUSED(st);
		}

		return;
	}

	if (m->port == 0) {
		return;
	}

	rr_net_peer_t peer = {.id = m->id, .host = m->host, .port = m->port};
	rr_status_t st = rr_server_net_ensure(srv);

	if (st == RR_OK) {
		st = rr_net_peers_add(srv->net, &peer);
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot link to the new node %d, status %d (host = %s, port = %u)",
		             (int) m->id, (int) st, m->host, (unsigned) m->port);
	}
}

static rr_status_t ops_persist(void *ctx, uint64_t term, int32_t vote)
{
	rr_server_group_t *g = ctx;

	g->vote.term = term;
	g->vote.voted_for = vote < 0 ? 0 : (uint64_t) vote;

	return rr_vote_save(g->dir, &g->vote);
}

static rr_status_t ops_truncate(void *ctx, uint64_t from_index)
{
	rr_server_group_t *g = ctx;

	rr_srvcl_log_cut(g, from_index);
	return rr_flusher_truncate_sync(g->flusher, from_index);
}

static rr_status_t grow_read_buf(struct rr_server *srv, uint32_t need)
{
	uint32_t cap = srv->read_cap == 0 ? READ_BUF_MIN : srv->read_cap;

	if (need > READ_BUF_MAX) {
		return RR_ERR_CORRUPT;
	}

	while (cap < need) {
		cap = cap > READ_BUF_MAX / 2 ? READ_BUF_MAX : cap * 2;
	}

	uint8_t *p = rr_realloc(RR_MEM_TXN, srv->read_buf, cap);

	if (p == NULL) {
		return RR_ERR_NOMEM;
	}

	srv->read_buf = p;
	srv->read_cap = cap;

	return RR_OK;
}

static rr_status_t ops_read(void *ctx, uint64_t first, uint32_t max_entries, uint32_t max_bytes,
                            rr_consensus_read_fn visit, void *visit_ctx)
{
	rr_server_group_t *g = ctx;
	struct rr_server *srv = g->srv;
	uint64_t want = (uint64_t) max_bytes + (uint64_t) max_entries * READ_ENTRY_HDR;
	uint32_t n = 0;
	uint32_t used = 0;
	uint32_t needed = 0;

	want = want > READ_BUF_MAX ? READ_BUF_MAX : want;

	/* One entry needs no room ahead: the buffer grows to the entry when it is larger. */
	rr_status_t st =
	    max_entries > 1 && srv->read_cap < want ? grow_read_buf(srv, (uint32_t) want) : RR_OK;

	if (st == RR_OK && srv->read_buf == NULL) {
		st = grow_read_buf(srv, 0);
	}

	while (st == RR_OK) {
		st = rr_flusher_read_range_sync(g->flusher, first, max_entries, (uint32_t) want,
		                                srv->read_buf, srv->read_cap, &n, &used, &needed);

		if (st != RR_ERR_INVALID) {
			break;
		}

		/* The first entry is larger than the buffer: take a buffer that holds it. */
		st = grow_read_buf(srv, needed);
	}

	uint32_t pos = 0;

	for (uint32_t i = 0; st == RR_OK && i < n; i++) {
		rr_flusher_entry_t fe;
		const uint8_t *payload;

		if (!rr_flusher_range_next(srv->read_buf, used, &pos, &fe, &payload)) {
			return RR_ERR_CORRUPT;
		}

		rr_consensus_entry_t e = {.index = first + i,
		                          .term = fe.term,
		                          .kind = fe.kind,
		                          .payload = payload,
		                          .payload_len = fe.payload_len};

		st = visit(visit_ctx, &e);
	}

	return st;
}

static rr_status_t ops_send(void *ctx, int32_t to, const rr_consensus_msg_t *msg)
{
	rr_server_group_t *g = ctx;
	struct rr_server *srv = g->srv;

	/* Before the network starts, a message is dropped like one to a peer that is down. */
	if (srv->net == NULL) {
		return RR_OK;
	}

#ifdef RR_TEST_HOOKS
	if (atomic_load(&srv->test_cut) == g->id + 1u) {
		return RR_OK;
	}
#endif

	rr_status_t st = rr_net_peers_send(srv->net, g->id, to, msg);

	/* A node that has no link, such as one that was just removed, is a peer that is down. */
	if (st == RR_ERR_INVALID) {
		RR_LOG_DEBUG("a message to node %d is dropped: no link", (int) to);

		return RR_OK;
	}

	return st;
}

/* One chunk of the snapshot stream. A failure waits before the next try: it comes every heartbeat.
 */
static rr_status_t ops_snapshot_chunk(void *ctx, int32_t to, uint64_t index, uint64_t offset,
                                      uint8_t *buf, size_t cap, size_t *len, bool *last)
{
	rr_server_group_t *g = ctx;
	const rr_snapshot_t *s = NULL;
	uint64_t now = 0;
	rr_status_t st = rr_srvclock_us(&now);

	if (st != RR_OK || (g->snap_retry_us != 0 && now < g->snap_retry_us)) {
		return RR_ERR_TIMEOUT;
	}

	st = rr_srvsnap_acquire(g, &s);

	if (st == RR_OK && s->index != index) {
		st = RR_ERR_CONFLICT;
	}

	if (st == RR_OK) {
		st = rr_snapshot_read(g->srv, s, offset, buf, cap, len, last);
	}

	if (st != RR_OK) {
		g->snap_retry_us = now + SNAP_RETRY_US;
		RR_LOG_ERROR(
		    "cannot send the snapshot at index %llu to node %d, status %d: the next try is "
		    "in 5 s",
		    (unsigned long long) index, (int) to, (int) st);

		return st;
	}

	if (offset == 0) {
		RR_LOG_INFO("sending the snapshot at index %llu (%llu bytes) to node %d",
		            (unsigned long long) index, (unsigned long long) s->stream_len, (int) to);
	}

	if (*last) {
		RR_LOG_INFO("the last chunk of the snapshot at index %llu went to node %d",
		            (unsigned long long) index, (int) to);
	}

	return RR_OK;
}

static uint64_t ops_monotonic_us(void *ctx)
{
	uint64_t now = 0;

	RR_UNUSED(ctx);

	if (rr_srvclock_us(&now) != RR_OK) {
		RR_LOG_ERROR("the monotonic clock failed");
	}

	return now;
}

static rr_status_t ops_snapshot_store(void *ctx, uint64_t index, uint64_t offset,
                                      const uint8_t *data, size_t len, bool last)
{
	return rr_srvsnap_store(ctx, index, offset, data, len, last);
}

static void ops_snapshot_clear(void *ctx)
{
	rr_srvsnap_recv_drop(ctx);
}

static uint64_t ops_written_index(void *ctx)
{
	const rr_server_group_t *g = ctx;

	return g->replay.apply != NULL ? rr_apply_written_index(g->replay.apply) : UINT64_MAX;
}

static rr_status_t ops_snapshot_load(void *ctx, uint64_t index, uint64_t term,
                                     rr_consensus_member_t *members, size_t max, size_t *count)
{
	return rr_srvsnap_load(ctx, index, term, members, max, count);
}

void rr_server_make_ops(rr_server_group_t *g, rr_consensus_ops_t *ops)
{
	ops->write = ops_write;
	ops->wait_synced = ops_wait_synced;
	ops->synced_index = ops_synced_index;
	ops->written_index = ops_written_index;
	ops->apply_ready = g->id == RR_GROUP_CLUSTER_ID ? NULL : ops_apply_ready;
	ops->apply = g->id == RR_GROUP_CLUSTER_ID ? ops_apply_cluster : ops_apply;
	ops->persist = ops_persist;
	ops->monotonic_us = ops_monotonic_us;
	ops->truncate = ops_truncate;
	ops->read = ops_read;
	ops->send = ops_send;
	ops->member_event = ops_member_event;
	ops->snapshot_chunk = ops_snapshot_chunk;
	ops->snapshot_store = ops_snapshot_store;
	ops->snapshot_clear = ops_snapshot_clear;
	ops->snapshot_load = ops_snapshot_load;
	ops->ctx = g;
}

void rr_server_wake(struct rr_server *srv)
{
	if (rr_mutex_lock(&srv->wake_mu) != RR_OK) {
		return;
	}

	/* Set even when awake: a Raft thread between its last look and its sleep must not sleep. */
	srv->wake_ready = true;

	if (atomic_load(&srv->sleeping)) {
		rr_status_t st = rr_cond_signal(&srv->wake_cv);

		RR_UNUSED(st);
	}

	rr_status_t st = rr_mutex_unlock(&srv->wake_mu);

	RR_UNUSED(st);
}
