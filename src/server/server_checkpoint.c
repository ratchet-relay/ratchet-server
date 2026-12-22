/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/assert.h"
#include "ratchet/core/log.h"
#include "ratchet/platform/clock.h"
#include "ratchet/server/server.h"
#include "server_clock_internal.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

#define SNAP_IDLE_US (60ull * 1000000ull)

/* A guess: a save this long stalls clients and Raft heartbeats enough to be seen. */
#define SLOW_SAVE_US 1000000ull

rr_status_t rr_server_checkpoint_fill(void *ctx, rr_meta_t *image)
{
	rr_server_group_t *g = ctx;
	const rr_meta_t *m = &g->replay.meta;

	rr_server_capture_group(g);
	rr_srvcur_capture(g);
	image->group_id = m->group_id;
	image->member_count = m->member_count;
	memcpy(image->members, m->members, m->member_count * sizeof(m->members[0]));
	image->members_index = m->members_index;
	image->setting_count = m->setting_count;
	memcpy(image->settings, m->settings, m->setting_count * sizeof(m->settings[0]));

	if (m->topic_id_hwm > image->topic_id_hwm) {
		image->topic_id_hwm = m->topic_id_hwm;
	}

	return rr_meta_set_local_cursors(image, m->local_cursors, m->local_cursor_count);
}

rr_status_t rr_server_checkpoint_save(void *ctx, const rr_meta_t *image)
{
	const rr_server_group_t *g = ctx;
	uint64_t start = 0;
	uint64_t end = 0;

	/* Real I/O time, on a thread other than Raft. */
	bool timed = rr_clock_monotonic_us(&start) == RR_OK;
	rr_status_t st = rr_meta_save(g->dir, image);

	if (timed && rr_clock_monotonic_us(&end) == RR_OK && end - start >= SLOW_SAVE_US) {
		RR_LOG_WARN("saving the checkpoint of group %u took %llu ms on its store thread (dir = %s)",
		            (unsigned) g->id, (unsigned long long) ((end - start) / 1000u), g->dir);
	}

	return st;
}

/* Capture the state at the applied index and queue the writers' sync. Stages the snapshot files. */
static rr_status_t checkpoint_begin(rr_server_group_t *g)
{
	uint64_t index = 0;

	g->ckpt_start_us = rr_hooks_active() ? rr_hooks_now_us() : 0;
	g->ckpt_term = 0;

	rr_status_t st = rr_apply_checkpoint_begin(g->replay.apply, &index);

	if (st != RR_OK) {
		return st;
	}

	g->ckpt_index = index;
	g->ckpt_pending = true;
	g->cur_dirty = false;

	/* The checkpoint is the state that a snapshot carries; extension files are at index now. */
	if (g->consensus != NULL && index > 0 && index == rr_consensus_applied_index(g->consensus)) {
		rr_status_t sn = rr_srvsnap_stage(g, index);

		if (sn == RR_OK) {
			g->ckpt_term = rr_consensus_applied_term(g->consensus);
		} else {
			RR_LOG_WARN("cannot stage or set the snapshot index %llu, status %d",
			            (unsigned long long) index, (int) sn);
		}
	}

	return RR_OK;
}

/*
 * Take the pending checkpoint once its store saved it; st is a failure from before. *done is false
 * while the writers still sync: nothing changed then.
 */
static rr_status_t checkpoint_finish(rr_server_group_t *g, rr_status_t st, bool *done)
{
	bool ready = st != RR_OK;

	*done = false;

	if (st == RR_OK) {
		st = rr_apply_checkpoint_poll(g->replay.apply, &ready);
		ready = ready || st != RR_OK;
	}

	if (!ready) {
		return RR_OK;
	}

	*done = true;

	if (st == RR_OK) {
		st = rr_apply_checkpoint_finish(g->replay.apply, &g->replay.meta);
	}

	rr_apply_checkpoint_abandon(g->replay.apply);
	g->ckpt_pending = false;

	if (st == RR_OK) {
		rr_srvheld_note(g);
		rr_srvtomb_saved(g, g->replay.meta.applied_index);
	} else {
		g->cur_dirty = true;
	}

	/* The final save takes a pending one after consensus is gone: no snapshot index then. */
	if (st == RR_OK && g->ckpt_term != 0 && g->consensus != NULL) {
		RR_ASSERT(g->ckpt_index <= rr_apply_written_index(g->replay.apply));

		rr_status_t sn = rr_consensus_set_snapshot(g->consensus, g->ckpt_index, g->ckpt_term);

		if (sn == RR_OK) {
			rr_srvsnap_stage_done(g, g->ckpt_index);
		} else {
			RR_LOG_WARN("cannot stage or set the snapshot index %llu, status %d",
			            (unsigned long long) g->ckpt_index, (int) sn);
		}
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot save the checkpoint, status %d: the next start replays the log",
		             (int) st);
	}

	if (g->ckpt_start_us != 0) {
		rr_ext_checkpoint_event_t ev = {0};

		ev.size = (uint32_t) sizeof(ev);
		ev.applied_index = g->replay.meta.applied_index;
		ev.start_us = g->ckpt_start_us;
		ev.group_id = g->id;
		ev.group_role = rr_srvext_role(g);
		rr_hooks_after_checkpoint(&ev, st == RR_OK ? 0 : 1);
	}

	return st;
}

void rr_server_checkpoint_abandon(rr_server_group_t *g)
{
	if (g->ckpt_pending) {
		rr_apply_checkpoint_abandon(g->replay.apply);
		g->ckpt_pending = false;
		g->cur_dirty = true;
	}
}

rr_status_t rr_server_save_checkpoint(rr_server_group_t *g)
{
	bool done = false;
	uint64_t left = 0;
	rr_status_t settled = rr_apply_store_settle(g->replay.apply, &left);

	/* The pending one first: the store may have saved it. One still out is freed by the begin. */
	if (g->ckpt_pending) {
		rr_status_t pending = checkpoint_finish(g, settled, &done);

		if (settled != RR_OK) {
			return pending;
		}
	}

	/* A checkpoint at the applied index with the store's older offsets would lose the entries. */
	if (rr_apply_store_behind(g->replay.apply)) {
		rr_server_checkpoint_abandon(g);
		RR_LOG_INFO("the final checkpoint of group %u is skipped: %llu decided entries are stored "
		            "at the next start",
		            (unsigned) g->id, (unsigned long long) left);
		return RR_OK;
	}

	rr_status_t st = checkpoint_begin(g);

	if (st == RR_OK) {
		st = rr_apply_store_drain(g->replay.apply);
	}

	st = checkpoint_finish(g, st, &done);
	RR_ASSERT(done);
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

	if (!cluster && g->ckpt_pending) {
		return false;
	}

#ifdef RR_TEST_HOOKS
	uint32_t halt = atomic_load(&srv->test_drop_halt);

	if (!cluster && (halt == 1 || halt == 2) && g->tomb_count > 0) {
		return false;
	}
#endif

	if (!dirty) {
		/* A failed group: the next start compacts its log. */
		if (!g->closing) {
			submit_compaction(g);
		}

		return false;
	}

	uint64_t start = 0;
	uint64_t end = 0;

	/* Real save time: the node answers nothing while it runs. */
	bool timed = rr_clock_monotonic_us(&start) == RR_OK;
	bool done = true;
	rr_status_t st = RR_OK;

	if (cluster) {
		st = rr_server_cluster_checkpoint(srv);
	} else {
		st = checkpoint_finish(g, checkpoint_begin(g), &done);
	}

	if (timed && rr_clock_monotonic_us(&end) == RR_OK && end - start >= SLOW_SAVE_US) {
		RR_LOG_WARN("the checkpoint of group %u took %llu ms, and the node answered nothing "
		            "meanwhile (segment_writeback_bytes = %llu, segment_writeback_interval = "
		            "%llu ms)",
		            (unsigned) g->id, (unsigned long long) ((end - start) / 1000u),
		            (unsigned long long) srv->cfg.global.segment_writeback_bytes,
		            (unsigned long long) srv->cfg.global.segment_writeback_ms);
	}

	if (st == RR_OK && done && !g->closing) {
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

	/* Take each pending checkpoint that its store saved. */
	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		if (!g->ckpt_pending) {
			continue;
		}

		bool done = false;
		rr_status_t st = checkpoint_finish(g, RR_OK, &done);

		if (done && st == RR_OK) {
			submit_compaction(g);
		}
	}

	/* A dropped topic's folder is aside: the checkpoint past the drop lets it be deleted. */
	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		if (g->ckpt_now && !g->ckpt_pending) {
			g->ckpt_now = false;

			if (!visit(srv, g)) {
				rr_srvtomb_release(g);
			}
		}
	}

	/* A group that failed with RR_ERR_CORRUPT: its last checkpoint, then the close. */
	for (rr_server_group_t *g = srv->closing; g != NULL; g = g->next) {
		bool done = false;

		/* A failed save is logged there, and the close names the entries it did not reach. */
		if (g->ckpt_pending) {
			rr_status_t st = RR_OK;

#ifdef RR_TEST_HOOKS
			/* Manual writers run only in a drain, as in the tick of an open group. */
			if (!atomic_load(&srv->test_writer_hold) && !srv->test_real_threads) {
				st = rr_apply_store_drain(g->replay.apply);
			}
#endif
			st = checkpoint_finish(g, st, &done);
			RR_UNUSED(st);
		} else if (g->ckpt_now) {
			g->ckpt_now = false;
			visit(srv, g);
		}
	}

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
void rr_server_test_store_ring(rr_server_t *srv, uint32_t entries)
{
	srv->test_store_ring = entries;
}

void rr_server_test_pin_bytes(rr_server_t *srv, uint64_t bytes)
{
	srv->test_pin_bytes = bytes;
}

void rr_server_test_writer_hold(rr_server_t *srv, bool hold)
{
	atomic_store(&srv->test_writer_hold, hold);
}

void rr_server_test_writer_fail(rr_server_t *srv, uint32_t runs, rr_status_t st)
{
	atomic_store(&srv->test_writer_st, (int) st);
	atomic_store(&srv->test_writer_fail, runs);
}

void rr_server_test_table_fail(rr_server_t *srv, uint32_t adds, rr_status_t st)
{
	atomic_store(&srv->test_table_st, (int) st);
	atomic_store(&srv->test_table_fail, adds);
}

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
