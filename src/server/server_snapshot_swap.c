/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/server/server.h"
#include "ratchet/server/snapshot_install.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

_Static_assert(sizeof(((rr_server_group_t *) 0)->topics_dir) + sizeof(RR_SNAPSHOT_TOPICS_STAGING) <=
                   RR_SNAPSHOT_RECV_TOPICS_MAX,
               "the staged topics of any data_dir fit the receiver");

rr_status_t rr_srvsnap_install_cfg(const rr_server_group_t *g, rr_snapshot_install_cfg_t *out,
                                   rr_srvsnap_paths_t *paths)
{
	const rr_global_config_t *c = &g->srv->cfg.global;
	bool cluster = g->id == RR_GROUP_CLUSTER_ID;

	/* Groups can receive a snapshot at the same time. */
	if (snprintf(paths->staging, sizeof(paths->staging), "%s/snapshot-in-%u", c->datadir,
	             (unsigned) g->id) >= (int) sizeof(paths->staging)) {
		return RR_ERR_INVALID;
	}

	paths->topics[0] = '\0';

	/* A rename cannot cross a filesystem: the topic files are staged where they will stay. */
	if (!cluster && snprintf(paths->topics, sizeof(paths->topics), "%s/%s", g->topics_dir,
	                         RR_SNAPSHOT_TOPICS_STAGING) >= (int) sizeof(paths->topics)) {
		return RR_ERR_INVALID;
	}

	memset(out, 0, sizeof(*out));
	out->staging = paths->staging;
	out->topics_staging = cluster ? NULL : paths->topics;
	out->group_dir = g->dir;
	out->data_dir = cluster ? g->files_dir : g->topics_dir;
	out->datadir = g->files_dir;
	out->group_id = g->id;
	out->file_bytes = cluster ? c->cluster_txlog_file_bytes : c->txlog_file_bytes;
	out->kek = g->srv->has_kek ? g->srv->kek : NULL;

	return RR_OK;
}

void rr_srvsnap_members(const rr_meta_t *m, rr_consensus_member_t *out, size_t max, size_t *count)
{
	size_t n = m->member_count < max ? m->member_count : max;

	memset(out, 0, max * sizeof(*out));

	for (size_t i = 0; i < n; i++) {
		out[i].id = (int32_t) m->members[i].id;
		out[i].voting = m->members[i].voting;
		out[i].read_only = m->members[i].read_only;
		out[i].port = m->members[i].port;
		memcpy(out[i].host, m->members[i].host, sizeof(out[i].host));
	}

	*count = n;
}

rr_status_t rr_srvsnap_restart_writer(rr_server_group_t *g)
{
	rr_flusher_config_t fcfg = {0};

	g->log_floor_set = rr_txlog_first_index(g->log);
	atomic_store(&g->log_first_index, g->log_floor_set);
	fcfg.log = g->log;
	fcfg.group_id = g->id;
	fcfg.idle_poll_ms = g->srv->cfg.global.flusher_idle_poll_ms;
	fcfg.mark_interval_ms = rr_server_mark_interval_ms(g->srv);

	return rr_flusher_start(&fcfg, &g->flusher);
}

rr_status_t rr_srvsnap_install(rr_server_group_t *g, const char *staging, uint64_t index,
                               uint64_t term, rr_consensus_member_t *members, size_t max,
                               size_t *count)
{
	struct rr_server *srv = g->srv;
	rr_snapshot_install_cfg_t ic;
	rr_srvsnap_paths_t own;
	rr_status_t st = rr_srvsnap_install_cfg(g, &ic, &own);

	if (st != RR_OK || g->log == NULL || g->flusher == NULL) {
		return RR_ERR_INVALID;
	}

	ic.staging = staging;

	/* From here the old state is gone: a failure leaves a node that cannot run. */
	rr_apply_store_stop(g->replay.apply);
	rr_flusher_stop(g->flusher);
	g->flusher = NULL;
	rr_server_checkpoint_abandon(g);
	rr_apply_writers_stop(g->replay.apply);
	rr_srvtomb_clear(g);
	rr_replay_result_free(&g->replay);
	rr_server_close_segments(g);
	rr_txlog_reader_close(g->cold_reader);
	g->cold_reader = NULL;
	rr_txlog_close(g->log);
	g->log = NULL;
	st = rr_snapshot_install(&ic, index, term);

	if (st == RR_OK) {
		st = rr_server_recover(g);
	}

	if (st == RR_OK && g->replay.meta.applied_index != index) {
		RR_LOG_ERROR("the installed checkpoint is at index %llu, the snapshot at %llu",
		             (unsigned long long) g->replay.meta.applied_index, (unsigned long long) index);
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		rr_txn_stamp_init(&g->stamp, g->replay.last_commit_ts_us);
		st = rr_srvsnap_restart_writer(g);
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("the snapshot at index %llu could not be installed, status %d "
		             "(data_dir = %s, txlog_dir = %s)",
		             (unsigned long long) index, (int) st, srv->cfg.global.data_dir,
		             srv->cfg.global.txlog_dir);

		return st;
	}

	rr_server_sweep_dead_topics(g);
	rr_srvext_apply_role(g);
	rr_apply_ext_restore(g->replay.apply);
	rr_apply_ext_check(g->replay.apply);
	rr_server_ext_sync(g);
	rr_server_settings_live(srv);
	rr_srvsnap_members(&g->replay.meta, members, max, count);
	g->members_index = g->replay.meta.members_index;

	return RR_OK;
}

rr_status_t rr_server_snapshot_install(rr_server_t *srv, uint32_t group_id, const char *staging,
                                       uint64_t index, uint64_t term,
                                       rr_consensus_member_t *members, size_t max, size_t *count)
{
	rr_server_group_t *g = rr_server_group_find_data(srv, group_id);

	if (g == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	return rr_srvsnap_install(g, staging, index, term, members, max, count);
}
