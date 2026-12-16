/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/platform/clock.h"
#include "ratchet/server/server.h"
#include "server_clock_internal.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

#define SNAP_IDLE_US (60ull * 1000000ull)

rr_status_t rr_server_save_checkpoint(rr_server_group_t *g)
{
	uint64_t start_us = rr_hooks_active() ? rr_hooks_now_us() : 0;
	rr_status_t st = rr_apply_checkpoint(g->replay.apply, &g->replay.meta);

	rr_server_capture_group(g);
	rr_srvcur_capture(g);

	if (st == RR_OK) {
		st = rr_meta_save(g->dir, &g->replay.meta);
	}

	if (st == RR_OK) {
		g->cur_dirty = false;
		rr_srvheld_note(g);
	}

	/* The checkpoint is the state that a snapshot carries. */
	if (st == RR_OK && g->consensus != NULL && g->replay.meta.applied_index > 0 &&
	    g->replay.meta.applied_index == rr_consensus_applied_index(g->consensus)) {
		rr_status_t sn = rr_srvsnap_stage(g, g->replay.meta.applied_index);

		if (sn == RR_OK) {
			sn = rr_consensus_set_snapshot(g->consensus, g->replay.meta.applied_index,
			                               rr_consensus_applied_term(g->consensus));
		}

		if (sn != RR_OK) {
			RR_LOG_WARN("cannot stage or set the snapshot index %llu, status %d",
			            (unsigned long long) g->replay.meta.applied_index, (int) sn);
		}
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot save the checkpoint, status %d: the next start replays the log",
		             (int) st);
	}

	if (start_us != 0) {
		rr_ext_checkpoint_event_t ev = {0};

		ev.size = (uint32_t) sizeof(ev);
		ev.applied_index = g->replay.meta.applied_index;
		ev.start_us = start_us;
		ev.group_id = g->id;
		ev.group_role = rr_srvext_role(g);
		rr_hooks_after_checkpoint(&ev, st == RR_OK ? 0 : 1);
	}

	return st;
}

/* Runs on the flusher thread, after the files are deleted. */
static void on_compacted(rr_flush_req_t *req, rr_status_t st)
{
	rr_server_group_t *g = req->ctx;

#ifdef RR_TEST_HOOKS
	rr_clock_sleep_ms(atomic_load(&g->srv->test_compact_delay_ms));
#endif

	/* Not the setting: a reload writes that on the Raft thread while this runs. */
	uint64_t retain = req->retain_bytes;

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
		ev.group_id = g->id;
		ev.group_role = g->compact_role;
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
	bool cluster = g->id == RR_GROUP_CLUSTER_ID;

	if (atomic_load(&g->compact_busy)) {
		return;
	}

	int32_t slowest = -1;
	uint64_t peers = rr_consensus_peer_floor(g->consensus, &slowest);
	uint64_t saved = g->replay.meta.applied_index;
	bool pinned = peers < saved;
	uint64_t floor = pinned ? peers : saved;
	uint64_t prepared = cluster ? UINT64_MAX : rr_server_prepared_floor(g);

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
	g->compact_role = rr_srvext_role(g);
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

/* A guess: a save this long stalls clients and Raft heartbeats enough to be seen. */
#define SLOW_SAVE_US 1000000ull

/* Starts writing back the segment data of every group once per segment_writeback_interval. */
static void writeback_tick(struct rr_server *srv, uint64_t now)
{
	uint64_t interval = srv->cfg.global.segment_writeback_ms * 1000u;

	if (interval == 0 || now - srv->last_writeback_us < interval) {
		return;
	}

	srv->last_writeback_us = now;

	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		rr_status_t st = rr_apply_writeback_all(g->replay.apply);

		if (st != RR_OK) {
			RR_LOG_ERROR("cannot start writing the topic segments to disk, status %d (group = %u, "
			             "data_dir = %s)",
			             (int) st, (unsigned) g->id, srv->cfg.global.data_dir);
		}
	}
}

/* A guess: half of a 20 ms tick, 5% of the default 200 ms Raft request timeout. */
#define CHECKPOINT_BUDGET_US 10000ull

static uint64_t checkpoint_budget(struct rr_server *srv)
{
#ifdef RR_TEST_HOOKS
	uint64_t test = atomic_load(&srv->test_checkpoint_budget);

	if (test != 0) {
		return test - 1;
	}
#else
	RR_UNUSED(srv);
#endif

	return CHECKPOINT_BUDGET_US;
}

/* The cluster group for id 0, else the data group with the lowest id at or above id. */
static rr_server_group_t *group_from(struct rr_server *srv, uint64_t id)
{
	rr_server_group_t *best = NULL;

	if (id == RR_GROUP_CLUSTER_ID) {
		return &srv->cluster;
	}

	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		if (g->id >= id && (best == NULL || g->id < best->id)) {
			best = g;
		}
	}

	return best;
}

/* Saves a dirty group and queues the compaction of a saved one. Returns true if it was dirty. */
static bool visit(struct rr_server *srv, rr_server_group_t *g)
{
	bool cluster = g == &srv->cluster;
	bool dirty = (!cluster && g->cur_dirty) ||
	             rr_consensus_applied_index(g->consensus) != g->replay.meta.applied_index;

	if (!dirty) {
		submit_compaction(g);
		return false;
	}

	uint64_t start = 0;
	uint64_t end = 0;

	/* Real save time: the node answers nothing while it runs. */
	bool timed = rr_clock_monotonic_us(&start) == RR_OK;
	rr_status_t st = cluster ? rr_server_cluster_checkpoint(srv) : rr_server_save_checkpoint(g);

	if (timed && rr_clock_monotonic_us(&end) == RR_OK && end - start >= SLOW_SAVE_US) {
		RR_LOG_WARN("the checkpoint of group %u took %llu ms, and the node answered nothing "
		            "meanwhile (segment_writeback_bytes = %llu, segment_writeback_interval = "
		            "%llu ms)",
		            (unsigned) g->id, (unsigned long long) ((end - start) / 1000u),
		            (unsigned long long) srv->cfg.global.segment_writeback_bytes,
		            (unsigned long long) srv->cfg.global.segment_writeback_ms);
	}

	if (st == RR_OK) {
		submit_compaction(g);
	}

	return true;
}

/* Visits groups in id order, the cluster group first, until a save passes the budget. */
static void checkpoint_round(struct rr_server *srv)
{
	uint64_t budget = checkpoint_budget(srv);
	uint64_t start = 0;

	/* The budget counts real save time, so it does not follow the server timers. */
	if (srv->checkpoint_pos == 0 || rr_clock_monotonic_us(&start) != RR_OK) {
		return;
	}

	while (srv->checkpoint_pos != 0) {
		rr_server_group_t *g = group_from(srv, srv->checkpoint_pos - 1);

		if (g == NULL) {
			srv->checkpoint_pos = 0;
			return;
		}

		srv->checkpoint_pos = (uint64_t) g->id + 2;

		uint64_t now = 0;

		if (visit(srv, g) && (rr_clock_monotonic_us(&now) != RR_OK || now - start >= budget)) {
			return;
		}
	}
}

rr_status_t rr_server_checkpoint_tick(struct rr_server *srv)
{
	uint64_t now = 0;

	if (rr_srvclock_us(&now) != RR_OK) {
		return RR_OK;
	}

	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		group_tick(g, now);
	}

	group_tick(&srv->cluster, now);
	writeback_tick(srv, now);

	if (srv->last_checkpoint_us == 0) {
		srv->last_checkpoint_us = now;
		return RR_OK;
	}

	if (srv->checkpoint_pos == 0) {
		if (now - srv->last_checkpoint_us < srv->cfg.global.checkpoint_interval_ms * 1000u) {
			return RR_OK;
		}

		srv->last_checkpoint_us = now;
		srv->checkpoint_pos = 1;
	}

	checkpoint_round(srv);
	return RR_OK;
}

#ifdef RR_TEST_HOOKS
void rr_server_test_checkpoint_budget(rr_server_t *srv, uint64_t us)
{
	atomic_store(&srv->test_checkpoint_budget, us + 1u);
}

void rr_server_test_compact_delay(rr_server_t *srv, uint32_t ms)
{
	atomic_store(&srv->test_compact_delay_ms, ms);
}
#endif

uint64_t rr_server_checkpoint_index(const rr_server_t *srv, uint32_t group_id)
{
	const rr_server_group_t *g = rr_server_group_find_const(srv, group_id);

	return g != NULL ? g->replay.meta.applied_index : 0;
}

int32_t rr_server_node_id(const rr_server_t *srv)
{
	return (int32_t) srv->cfg.global.node_id;
}

uint64_t rr_server_log_floor(const rr_server_t *srv, uint32_t group_id)
{
	const rr_server_group_t *g = rr_server_group_find_const(srv, group_id);

	return g != NULL ? g->log_floor_set : 0;
}

uint64_t rr_server_snapshot_index(const rr_server_t *srv, uint32_t group_id)
{
	const rr_server_group_t *g = rr_server_group_find_const(srv, group_id);

	return g != NULL ? rr_consensus_snapshot_index(g->consensus) : 0;
}
