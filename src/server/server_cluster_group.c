/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>

#include "ratchet/core/log.h"
#include "ratchet/platform/dir.h"
#include "ratchet/storage/extblob.h"
#include "ratchet/storage/metafile.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

static rr_status_t drop_blobs(void *ctx, const rr_topic_def_t *def, uint64_t index)
{
	const struct rr_server *srv = ctx;

	RR_UNUSED(index);

	return rr_extblob_remove_topic(srv->cluster.files_dir, def->topic_id);
}

/* The member list of a copy whose install was cut short, to save again after the wipe. */
static rr_status_t keep_members(const rr_server_group_t *g, rr_meta_t *out)
{
	rr_meta_t m;
	rr_status_t st = rr_meta_load(g->dir, g->id, &m);

	if (st == RR_ERR_NOT_FOUND || st == RR_ERR_CORRUPT) {
		rr_meta_free(&m);
		return RR_OK;
	}

	for (size_t i = 0; st == RR_OK && i < m.member_count; i++) {
		out->members[i] = m.members[i];
	}

	out->member_count = st == RR_OK ? m.member_count : 0;
	rr_meta_free(&m);
	return st;
}

rr_status_t rr_server_cluster_open(struct rr_server *srv)
{
	rr_server_group_t *g = &srv->cluster;
	int n =
	    snprintf(g->dir, sizeof(g->dir), "%s/%u", srv->cfg.global.txlog_dir, RR_GROUP_CLUSTER_ID);

	g->srv = srv;
	g->id = RR_GROUP_CLUSTER_ID;
	rr_vote_init(&g->vote, g->id);

	if (n < 0 || (size_t) n >= sizeof(g->dir)) {
		return RR_ERR_INVALID;
	}

	rr_snapshot_install_cfg_t icfg;
	rr_srvsnap_paths_t paths;
	bool wiped = false;
	rr_meta_t kept;
	rr_status_t st = rr_srvsnap_install_cfg(g, &icfg, &paths);

	rr_meta_init(&kept, g->id);

	/* The mark goes first: a crash after the wipe must not leave a mark with no saved state. */
	if (st == RR_OK && rr_snapshot_install_pending(&icfg)) {
		st = keep_members(g, &kept);

		rr_status_t vst = st == RR_OK ? rr_vote_load(g->dir, &g->vote) : RR_OK;

		/* A list with no good vote file is a lost copy: no vote is made up, the mark stays. */
		if (vst == RR_ERR_CORRUPT || (vst == RR_ERR_NOT_FOUND && kept.member_count > 0)) {
			RR_LOG_ERROR(
			    "the vote file of the cluster group is damaged, or missing next to a "
			    "saved member list, status %d: its vote is never guessed, the copy is held "
			    "out as a lost copy (txlog_dir = %s)",
			    (int) vst, srv->cfg.global.txlog_dir);
			g->held_out = true;
			kept.member_count = 0;
		} else if (vst != RR_OK && vst != RR_ERR_NOT_FOUND) {
			st = vst;
		}

		/* The wipe keeps the vote. The floor: no vote from this copy until it has the log again. */
		if (st == RR_OK && !g->held_out) {
			g->vote.join_floor = UINT64_MAX;
			st = rr_vote_save(g->dir, &g->vote);
		}

		if (st == RR_OK && !g->held_out) {
			st = rr_srvheld_remove(srv, g->id);
			g->held_mark = false;
		}
	}

	if (st == RR_OK) {
		st = rr_snapshot_install_recover(&icfg, &wiped);
	}

	if (st == RR_OK && wiped && kept.member_count > 0) {
		st = rr_meta_save(g->dir, &kept);
	}

	rr_meta_free(&kept);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot clean up a cut-short snapshot install of the cluster group, status %d "
		             "(txlog_dir = %s)",
		             (int) st, srv->cfg.global.txlog_dir);
		return st;
	}

	st = rr_dir_create(srv->cfg.global.txlog_dir);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot create the transaction log folder, status %d (txlog_dir = %s)",
		             (int) st, srv->cfg.global.txlog_dir);
		return st;
	}

	rr_txlog_config_t lcfg = {0};

	lcfg.dir = g->dir;
	lcfg.group_id = g->id;
	lcfg.file_bytes = srv->cfg.global.cluster_txlog_file_bytes;
	lcfg.kek = srv->has_kek ? srv->kek : NULL;
	st = rr_server_recover_synced_index(g, &lcfg.synced_through);

	if (st != RR_OK) {
		return st;
	}

	st = rr_txlog_open(&lcfg, &g->log);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot open the cluster group log, status %d (synced through entry %llu, "
		             "synced mark at entry %llu, txlog_dir = %s)",
		             (int) st, (unsigned long long) lcfg.synced_through,
		             (unsigned long long) rr_server_recover_marked_index(g),
		             srv->cfg.global.txlog_dir);
		return st;
	}

	rr_apply_topic_ops_t topic_ops = {.definitions_only = true,
	                                  .drop = drop_blobs,
	                                  .ext_blob_write = rr_server_cluster_blob_write,
	                                  .ext_blob_remove = rr_server_cluster_blob_remove,
	                                  .file_version = rr_server_ext_file_version,
	                                  .file_write = rr_server_ext_file_write,
	                                  .file_remove = rr_server_ext_file_remove,
	                                  .ctx = srv};
	rr_replay_config_t rcfg = {0};

	rcfg.log = g->log;
	rcfg.meta_dir = g->dir;
	rcfg.group_id = g->id;
	rcfg.topic_ops = &topic_ops;
	rcfg.default_group_row = true;
	st = rr_replay_open(&rcfg, &g->replay);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot open the saved state of the cluster group, status %d (txlog_dir = %s)",
		             (int) st, srv->cfg.global.txlog_dir);
		rr_txlog_close(g->log);
		g->log = NULL;

		return st;
	}

	st = rr_server_settings_load(srv);

	if (st != RR_OK) {
		rr_replay_result_free(&g->replay);
		rr_txlog_close(g->log);
		g->log = NULL;
	}

	return st;
}

rr_status_t rr_server_cluster_install(struct rr_server *srv, const char *staging, uint64_t index,
                                      uint64_t term, rr_consensus_member_t *members, size_t max,
                                      size_t *count)
{
	rr_server_group_t *g = &srv->cluster;
	uint64_t frame_bytes = srv->cfg.global.max_frame_bytes;
	rr_snapshot_install_cfg_t ic;
	rr_srvsnap_paths_t own;
	rr_status_t st = rr_srvsnap_install_cfg(g, &ic, &own);

	if (st != RR_OK || g->log == NULL || g->flusher == NULL) {
		return RR_ERR_INVALID;
	}

#ifdef RR_TEST_HOOKS
	if (srv->test_install_fail != RR_OK) {
		return srv->test_install_fail;
	}
#endif

	ic.staging = staging;

	/* From here the old state is gone: a failure leaves a node that cannot run. */
	rr_flusher_stop(g->flusher);
	g->flusher = NULL;
	rr_replay_result_free(&g->replay);
	rr_txlog_close(g->log);
	g->log = NULL;
	st = rr_snapshot_install(&ic, index, term);

	if (st == RR_OK) {
		st = rr_server_cluster_open(srv);
	}

	/* The network keeps the frame size that it started with. */
	srv->cfg.global.max_frame_bytes = frame_bytes;

	if (st == RR_OK && g->replay.meta.applied_index != index) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		st = rr_srvsnap_restart_writer(g);
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("the cluster group snapshot at index %llu could not be installed, status %d "
		             "(txlog_dir = %s)",
		             (unsigned long long) index, (int) st, srv->cfg.global.txlog_dir);

		return st;
	}

	/* The hooks of a topic may need a global file that only now arrived. */
	for (rr_server_group_t *d = srv->groups; d != NULL; d = d->next) {
		d->follow_epoch = 0;
		rr_apply_ext_restore(d->replay.apply);
	}

	rr_server_settings_live(srv);
	rr_srvsnap_members(&g->replay.meta, members, max, count);
	g->members_index = g->replay.meta.members_index;

	return RR_OK;
}

rr_status_t rr_server_cluster_checkpoint(struct rr_server *srv)
{
	/* A forming node keeps no list of its own: a restart, at any address, is still forming. */
	if (srv->forming) {
		return RR_OK;
	}

	rr_server_group_t *g = &srv->cluster;
	rr_meta_t image;

	rr_meta_init(&image, g->id);

	rr_status_t st = rr_apply_checkpoint(g->replay.apply, &image);

	if (st == RR_OK) {
		st = rr_server_checkpoint_fill(g, &image);
	}

	if (st == RR_OK) {
		st = rr_meta_save(g->dir, &image);
	}

	if (st != RR_OK) {
		rr_meta_free(&image);
		RR_LOG_ERROR("cannot save the state of the cluster group, status %d (txlog_dir = %s)",
		             (int) st, srv->cfg.global.txlog_dir);

		return st;
	}

	/* Compaction deletes the log up to applied_index: the state here is never ahead of the file. */
	rr_meta_free(&g->replay.meta);
	g->replay.meta = image;
	rr_srvheld_note(g);

	uint64_t index = g->replay.meta.applied_index;

	if (g->consensus == NULL || index == 0 || index != rr_consensus_applied_index(g->consensus)) {
		return RR_OK;
	}

	st = rr_srvsnap_stage(g, index);

	if (st == RR_OK) {
		st =
		    rr_consensus_set_snapshot(g->consensus, index, rr_consensus_applied_term(g->consensus));
	}

	if (st == RR_OK) {
		rr_srvsnap_stage_done(g, index);
	}

	if (st != RR_OK) {
		RR_LOG_WARN("cannot stage or set the snapshot index %llu of the cluster group, status %d",
		            (unsigned long long) index, (int) st);
	}

	return RR_OK;
}

void rr_server_cluster_stop(struct rr_server *srv)
{
	rr_server_group_t *g = &srv->cluster;

	if (g->flusher != NULL) {
		rr_flusher_stop(g->flusher);
		g->flusher = NULL;
	}

	rr_consensus_destroy(g->consensus);
	g->consensus = NULL;
}

void rr_server_cluster_close(struct rr_server *srv, bool checkpoint)
{
	rr_server_group_t *g = &srv->cluster;

	if (g->log == NULL) {
		return;
	}

	rr_status_t st = checkpoint ? rr_server_cluster_checkpoint(srv) : RR_OK;

	RR_UNUSED(st);
	rr_replay_result_free(&g->replay);
	rr_txlog_close(g->log);
	g->log = NULL;
}
