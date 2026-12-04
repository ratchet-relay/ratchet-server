#include <stdio.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/server/server.h"
#include "ratchet/server/snapshot_install.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

#define STAGING_NAME "snapshot-in"

rr_status_t rr_srvsnap_install_cfg(const struct rr_server *srv, rr_snapshot_install_cfg_t *out,
                                   char *staging, size_t cap)
{
	const rr_global_config_t *g = &srv->cfg.global;

	if (snprintf(staging, cap, "%s/" STAGING_NAME, g->datadir) >= (int) cap) {
		return RR_ERR_INVALID;
	}

	memset(out, 0, sizeof(*out));
	out->staging = staging;
	out->group_dir = srv->data.dir;
	out->data_dir = g->data_dir;
	out->datadir = g->datadir;
	out->group_id = RR_SERVER_GROUP_ID;
	out->file_bytes = g->txlog_file_bytes;
	out->kek = srv->has_kek ? srv->kek : NULL;

	return RR_OK;
}

static void members_from_meta(const rr_meta_t *m, rr_consensus_member_t *out, size_t max,
                              size_t *count)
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

/* The state that consensus keeps in step with the log: the stamp, the floor and the flusher. */
static rr_status_t restart_writer(struct rr_server *srv)
{
	rr_flusher_config_t fcfg = {0};

	rr_txn_stamp_init(&srv->stamp, srv->data.replay.last_commit_ts_us);
	srv->log_floor_set = rr_txlog_first_index(srv->data.log);
	atomic_store(&srv->log_first_index, srv->log_floor_set);
	fcfg.log = srv->data.log;
	fcfg.idle_poll_ms = srv->cfg.global.flusher_idle_poll_ms;

	return rr_flusher_start(&fcfg, &srv->data.flusher);
}

rr_status_t rr_server_snapshot_install(rr_server_t *srv, const char *staging, uint64_t index,
                                       uint64_t term, rr_consensus_member_t *members, size_t max,
                                       size_t *count)
{
	rr_snapshot_install_cfg_t ic;
	char own[1024];
	rr_status_t st = rr_srvsnap_install_cfg(srv, &ic, own, sizeof(own));

	if (st != RR_OK || srv->data.log == NULL || srv->data.flusher == NULL) {
		return RR_ERR_INVALID;
	}

	ic.staging = staging;

	/* From here the old state is gone: a failure leaves a node that cannot run. */
	rr_flusher_stop(srv->data.flusher);
	srv->data.flusher = NULL;
	rr_replay_result_free(&srv->data.replay);
	rr_server_close_segments(srv);
	rr_txlog_close(srv->data.log);
	srv->data.log = NULL;
	st = rr_snapshot_install(&ic, index, term);

	if (st == RR_OK) {
		st = rr_server_recover(srv);
	}

	if (st == RR_OK && srv->data.replay.meta.applied_index != index) {
		RR_LOG_ERROR("the installed checkpoint is at index %llu, the snapshot at %llu",
		             (unsigned long long) srv->data.replay.meta.applied_index,
		             (unsigned long long) index);
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		st = restart_writer(srv);
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("the snapshot at index %llu could not be installed, status %d "
		             "(data_dir = %s, txlog_dir = %s)",
		             (unsigned long long) index, (int) st, srv->cfg.global.data_dir,
		             srv->cfg.global.txlog_dir);

		return st;
	}

	rr_server_sweep_dead_topics(srv);
	rr_apply_ext_restore(srv->data.replay.apply);
	rr_apply_ext_check(srv->data.replay.apply);
	rr_server_ext_sync(srv);
	rr_server_settings_live(srv);
	members_from_meta(&srv->data.replay.meta, members, max, count);

	return RR_OK;
}
