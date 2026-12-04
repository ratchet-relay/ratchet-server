#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/platform/clock.h"
#include "ratchet/server/server.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

#define SNAP_IDLE_US (60ull * 1000000ull)

rr_status_t rr_server_save_checkpoint(struct rr_server *srv)
{
	uint64_t start_us = rr_hooks_active() ? rr_hooks_now_us() : 0;
	rr_status_t st = rr_apply_checkpoint(srv->data.replay.apply, &srv->data.replay.meta);

	rr_server_capture_group(&srv->data);
	rr_srvcur_capture(srv);

	if (st == RR_OK) {
		st = rr_meta_save(srv->data.dir, &srv->data.replay.meta);
	}

	if (st == RR_OK) {
		srv->cur_dirty = false;
	}

	/* The checkpoint is the state that a snapshot carries. */
	if (st == RR_OK && srv->data.consensus != NULL && srv->data.replay.meta.applied_index > 0 &&
	    srv->data.replay.meta.applied_index == rr_consensus_applied_index(srv->data.consensus)) {
		rr_status_t sn = rr_srvsnap_stage(&srv->data, srv->data.replay.meta.applied_index);

		if (sn == RR_OK) {
			sn = rr_consensus_set_snapshot(srv->data.consensus, srv->data.replay.meta.applied_index,
			                               rr_consensus_applied_term(srv->data.consensus));
		}

		if (sn != RR_OK) {
			RR_LOG_WARN("cannot stage or set the snapshot index %llu, status %d",
			            (unsigned long long) srv->data.replay.meta.applied_index, (int) sn);
		}
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot save the checkpoint, status %d: the next start replays the log",
		             (int) st);
	}

	if (start_us != 0) {
		rr_ext_checkpoint_event_t ev = {0};

		ev.size = (uint32_t) sizeof(ev);
		ev.applied_index = srv->data.replay.meta.applied_index;
		ev.start_us = start_us;
		rr_hooks_after_checkpoint(&ev, st == RR_OK ? 0 : 1);
	}

	return st;
}

/* Runs on the flusher thread, after the files are deleted. */
static void on_compacted(rr_flush_req_t *req, rr_status_t st)
{
	rr_server_group_t *g = req->ctx;
	const struct rr_server *srv = g->srv;
	uint64_t retain = srv->cfg.global.txlog_retain_bytes;

	if (st != RR_OK) {
		RR_LOG_ERROR("log compaction failed, status %d", (int) st);
	} else if (g->compact_pinned && req->log_bytes > retain) {
		RR_LOG_WARN("the transaction log is held by node %d, %llu entries behind: %llu bytes on "
		            "disk (txlog_retain_bytes = %llu)",
		            (int) g->compact_slowest, (unsigned long long) g->compact_lag,
		            (unsigned long long) req->log_bytes, (unsigned long long) retain);
	} else {
		RR_LOG_DEBUG("log compaction done, floor %llu, %llu bytes on disk",
		             (unsigned long long) req->at_index, (unsigned long long) req->log_bytes);
	}

	if (g->compact_start_us != 0) {
		rr_ext_compact_event_t ev = {0};

		ev.size = (uint32_t) sizeof(ev);
		ev.pinned = g->compact_pinned ? 1u : 0u;
		ev.floor_index = req->at_index;
		ev.log_bytes = req->log_bytes;
		ev.start_us = g->compact_start_us;
		rr_hooks_after_compact(&ev, st == RR_OK ? 0 : 1);
	}

	if (st == RR_OK) {
		atomic_store(&g->log_first_index, req->first_index);
	}

	atomic_store(&g->compact_busy, false);
}

static void submit_compaction(rr_server_group_t *g)
{
	struct rr_server *srv = g->srv;
	bool cluster = g->id == RR_SERVER_CLUSTER_GROUP_ID;

	if (atomic_load(&g->compact_busy)) {
		return;
	}

	int32_t slowest = -1;
	uint64_t peers = rr_consensus_peer_floor(g->consensus, &slowest);
	uint64_t saved = g->replay.meta.applied_index;
	bool pinned = peers < saved;
	uint64_t floor = pinned ? peers : saved;
	uint64_t prepared = cluster ? UINT64_MAX : rr_server_prepared_floor(srv);

	if (prepared < floor) {
		floor = prepared;
	}

	if (floor == 0 || (floor <= g->last_compact_floor && !pinned)) {
		return;
	}

	g->compact_pinned = pinned;
	g->compact_slowest = slowest;
	g->compact_lag = pinned ? saved - peers : 0;

	rr_flush_req_t *req = &g->compact_req;

	memset(req, 0, sizeof(*req));
	req->op = RR_FLUSH_COMPACT;
	req->at_index = floor;
	req->retain_bytes = srv->cfg.global.txlog_retain_bytes;
	req->done = on_compacted;
	req->ctx = g;
	g->compact_start_us = !cluster && rr_hooks_active() ? rr_hooks_now_us() : 0;
	atomic_store(&g->compact_busy, true);

	rr_status_t st = rr_flusher_submit(g->flusher, req);

	if (st != RR_OK) {
		atomic_store(&g->compact_busy, false);
		RR_LOG_WARN("cannot queue the log compaction, status %d", (int) st);

		return;
	}

	g->last_compact_floor = floor;
}

/* Tell consensus the first log index after a delete, and free a manifest that no peer reads. */
static void group_tick(rr_server_group_t *g, uint64_t now)
{
	uint64_t first = atomic_load(&g->log_first_index);

	if (first != g->log_floor_set) {
		rr_consensus_set_log_floor(g->consensus, first);
		g->log_floor_set = first;
	}

	if (g->snap != NULL && now - g->snap_used_us > SNAP_IDLE_US) {
		rr_srvsnap_release(g);
	}
}

rr_status_t rr_server_checkpoint_tick(struct rr_server *srv)
{
	uint64_t now = 0;

	if (rr_clock_monotonic_us(&now) != RR_OK) {
		return RR_OK;
	}

	group_tick(&srv->data, now);
	group_tick(&srv->cluster, now);

	if (srv->last_checkpoint_us == 0) {
		srv->last_checkpoint_us = now;
		return RR_OK;
	}

	if (now - srv->last_checkpoint_us < srv->cfg.global.checkpoint_interval_ms * 1000u) {
		return RR_OK;
	}

	srv->last_checkpoint_us = now;

	if (rr_consensus_applied_index(srv->cluster.consensus) ==
	        srv->cluster.replay.meta.applied_index ||
	    rr_server_cluster_checkpoint(srv) == RR_OK) {
		submit_compaction(&srv->cluster);
	}

	if ((rr_consensus_applied_index(srv->data.consensus) != srv->data.replay.meta.applied_index ||
	     srv->cur_dirty) &&
	    rr_server_save_checkpoint(srv) != RR_OK) {
		return RR_OK;
	}

	submit_compaction(&srv->data);

	return RR_OK;
}

uint64_t rr_server_checkpoint_index(const rr_server_t *srv)
{
	return srv->data.replay.meta.applied_index;
}

int32_t rr_server_node_id(const rr_server_t *srv)
{
	return (int32_t) srv->cfg.global.node_id;
}

uint64_t rr_server_log_floor(const rr_server_t *srv)
{
	return srv->data.log_floor_set;
}

uint64_t rr_server_snapshot_index(const rr_server_t *srv)
{
	return rr_consensus_snapshot_index(srv->data.consensus);
}
