#include "ratchet/core/limits.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/cond.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/server/snapshot.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

#define SNAP_RETRY_US (5u * 1000000u)

#define READ_BUF_MIN 4096u
#define READ_ENTRY_HDR 13u /* the packed header of an entry, see txn/flusher_range.c */
#define READ_BUF_MAX (RR_TXN_ENTRY_MAX_BYTES + READ_ENTRY_HDR)
#define SLOT_WAIT_MS 2u
#define SLOT_WAIT_TRIES 2500u /* about 5 s */

/* Runs on the flusher thread, after the synced index is published. */
static void on_flushed(rr_flush_req_t *req, rr_status_t st)
{
	struct rr_server *srv = req->ctx;

	if (st != RR_OK) {
		RR_LOG_ERROR("log write failed, status %d", (int) st);
	}

	rr_pool_put_remote(srv->reqs, req);
	rr_server_wake(srv);
}

/* The writer is behind: wait for it to hand a request back. An error stops the node. */
static rr_flush_req_t *get_req_wait(struct rr_server *srv, uint64_t index)
{
	rr_flush_req_t *req = NULL;

	if (index > 1 && rr_flusher_wait_synced(srv->data.flusher, index - 1) != RR_OK) {
		return NULL;
	}

	for (unsigned i = 0; i < SLOT_WAIT_TRIES && req == NULL; i++) {
		req = rr_pool_get(srv->reqs);

		if (req == NULL && rr_mutex_lock(&srv->wake_mu) == RR_OK) {
			rr_status_t st = rr_cond_timedwait(&srv->wake_cv, &srv->wake_mu, SLOT_WAIT_MS);

			RR_UNUSED(st);
			st = rr_mutex_unlock(&srv->wake_mu);
			RR_UNUSED(st);
		}
	}

	return req;
}

static rr_status_t ops_write(void *ctx, const rr_consensus_entry_t *e)
{
	struct rr_server *srv = ctx;
	rr_flush_req_t *req = rr_pool_get(srv->reqs);

	if (req == NULL) {
		req = get_req_wait(srv, e->index);
	}

	if (req == NULL) {
		return RR_ERR_NOMEM;
	}

	req->op = RR_FLUSH_APPEND;
	req->kind = e->kind;
	req->term = e->term;
	req->payload = e->payload;
	req->payload_len = e->payload_len;
	req->expected_index = e->index;
	req->done = on_flushed;
	req->ctx = srv;

	rr_status_t st = rr_flusher_submit(srv->data.flusher, req);

	if (st != RR_OK) {
		rr_pool_put(srv->reqs, req);
	}

	return st;
}

static rr_status_t ops_wait_synced(void *ctx, uint64_t index)
{
	struct rr_server *srv = ctx;

	return rr_flusher_wait_synced(srv->data.flusher, index);
}

static uint64_t ops_synced_index(void *ctx)
{
	struct rr_server *srv = ctx;

	return rr_flusher_synced_index(srv->data.flusher);
}

static rr_status_t ops_apply(void *ctx, const rr_consensus_entry_t *e)
{
	struct rr_server *srv = ctx;
	rr_txlog_entry_t te = {0};

	te.index = e->index;
	te.term = e->term;
	te.kind = e->kind;
	te.group_id = RR_SERVER_GROUP_ID;
	te.payload = e->payload;
	te.payload_len = e->payload_len;

	rr_status_t st = rr_apply_entry(srv->data.replay.apply, &te);

	if (st == RR_OK && te.kind == RR_TXLOG_SETTING) {
		st = rr_server_settings_apply(srv, te.payload, te.payload_len);
	}

	return st;
}

/* A node came or went. Runs on the Raft thread, from inside consensus. */
static void ops_member_event(void *ctx, int added, const rr_consensus_member_t *m)
{
	struct rr_server *srv = ctx;

	if (!added) {
		if (srv->net != NULL) {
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
	struct rr_server *srv = ctx;

	srv->data.replay.meta.term = term;
	srv->data.replay.meta.voted_for = vote < 0 ? 0 : (uint64_t) vote;

	return rr_meta_save(srv->data.dir, &srv->data.replay.meta);
}

static rr_status_t ops_truncate(void *ctx, uint64_t from_index)
{
	struct rr_server *srv = ctx;

	return rr_flusher_truncate_sync(srv->data.flusher, from_index);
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
	struct rr_server *srv = ctx;
	uint64_t want = (uint64_t) max_bytes + (uint64_t) max_entries * READ_ENTRY_HDR;
	uint32_t n = 0;
	uint32_t used = 0;
	uint32_t needed = 0;

	want = want > READ_BUF_MAX ? READ_BUF_MAX : want;

	rr_status_t st = srv->read_cap < want ? grow_read_buf(srv, (uint32_t) want) : RR_OK;

	if (st == RR_OK && srv->read_buf == NULL) {
		st = grow_read_buf(srv, 0);
	}

	while (st == RR_OK) {
		uint32_t cap = want < srv->read_cap ? (uint32_t) want : srv->read_cap;

		st = rr_flusher_read_range_sync(srv->data.flusher, first, max_entries, srv->read_buf, cap, &n,
		                                &used, &needed);

		if (st != RR_ERR_INVALID) {
			break;
		}

		/* The first entry is larger than the cap: take a buffer that holds it. */
		want = needed;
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
	struct rr_server *srv = ctx;

	/* Before the network starts, a message is dropped like one to a peer that is down. */
	if (srv->net == NULL) {
		return RR_OK;
	}

	rr_status_t st = rr_net_peers_send(srv->net, RR_SERVER_GROUP_ID, to, msg);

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
	struct rr_server *srv = ctx;
	const rr_snapshot_t *s = NULL;
	uint64_t now = 0;
	rr_status_t st = rr_clock_monotonic_us(&now);

	if (st != RR_OK || (srv->snap_retry_us != 0 && now < srv->snap_retry_us)) {
		return RR_ERR_TIMEOUT;
	}

	st = rr_snapshot_acquire(srv, &s);

	if (st == RR_OK && s->index != index) {
		st = RR_ERR_CONFLICT;
	}

	if (st == RR_OK) {
		st = rr_snapshot_read(srv, s, offset, buf, cap, len, last);
	}

	if (st != RR_OK) {
		srv->snap_retry_us = now + SNAP_RETRY_US;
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

	if (rr_clock_monotonic_us(&now) != RR_OK) {
		RR_LOG_ERROR("the monotonic clock failed");
	}

	return now;
}

void rr_server_make_ops(struct rr_server *srv, rr_consensus_ops_t *ops)
{
	ops->write = ops_write;
	ops->wait_synced = ops_wait_synced;
	ops->synced_index = ops_synced_index;
	ops->apply = ops_apply;
	ops->persist = ops_persist;
	ops->monotonic_us = ops_monotonic_us;
	ops->truncate = ops_truncate;
	ops->read = ops_read;
	ops->send = ops_send;
	ops->member_event = ops_member_event;
	ops->snapshot_chunk = ops_snapshot_chunk;
	ops->snapshot_store = rr_server_snapshot_store;
	ops->snapshot_clear = rr_server_snapshot_clear;
	ops->snapshot_load = rr_server_snapshot_load;
	ops->ctx = srv;
}

void rr_server_wake(struct rr_server *srv)
{
	if (!atomic_load(&srv->sleeping)) {
		return;
	}

	if (rr_mutex_lock(&srv->wake_mu) != RR_OK) {
		return;
	}

	srv->wake_ready = true;

	rr_status_t st = rr_cond_signal(&srv->wake_cv);

	RR_UNUSED(st);
	st = rr_mutex_unlock(&srv->wake_mu);
	RR_UNUSED(st);
}
