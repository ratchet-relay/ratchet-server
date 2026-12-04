#include <stdio.h>

#include "ratchet/core/log.h"
#include "ratchet/platform/dir.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

rr_status_t rr_server_recover(struct rr_server *srv)
{
	int n = snprintf(srv->data.dir, sizeof(srv->data.dir), "%s/%u", srv->cfg.global.txlog_dir,
	                 RR_SERVER_GROUP_ID);

	if (n < 0 || (size_t) n >= sizeof(srv->data.dir)) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_dir_create(srv->cfg.global.txlog_dir);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot create the transaction log folder, status %d (txlog_dir = %s)",
		             (int) st, srv->cfg.global.txlog_dir);
		return st;
	}

	rr_snapshot_install_cfg_t icfg;
	char staging[1024];
	bool wiped = false;

	st = rr_srvsnap_install_cfg(srv, &icfg, staging, sizeof(staging));

	if (st == RR_OK) {
		st = rr_snapshot_install_recover(&icfg, &wiped);
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot clean up a cut-short snapshot install, status %d (data_dir = %s)",
		             (int) st, srv->cfg.global.data_dir);

		return st;
	}

	rr_txlog_config_t lcfg = {0};

	lcfg.dir = srv->data.dir;
	lcfg.group_id = RR_SERVER_GROUP_ID;
	lcfg.file_bytes = srv->cfg.global.txlog_file_bytes;
	lcfg.kek = srv->has_kek ? srv->kek : NULL;
	st = rr_txlog_open(&lcfg, &srv->data.log);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot open the transaction log, status %d (txlog_dir = %s, "
		             "file_encryption_enabled = %s)",
		             (int) st, srv->cfg.global.txlog_dir,
		             srv->cfg.global.encryption_enabled ? "true" : "false");
		return st;
	}

	/* Topics come from TOPIC_CREATE entries and the checkpoint, until the metadata group exists. */
	rr_apply_topic_ops_t topic_ops = {.open_topic = rr_server_open_topic,
	                                  .roll = rr_server_roll_segment,
	                                  .detach = rr_server_detach_files,
	                                  .drop = rr_server_drop_files,
	                                  .scan_ids = rr_server_scan_ids,
	                                  .write_id_index = rr_server_write_id_index,
	                                  .ext_blob_write = rr_server_ext_blob_write,
	                                  .ext_blob_remove = rr_server_ext_blob_remove,
	                                  .ext_blob_read = rr_server_ext_blob_read,
	                                  .ext_state = rr_server_ext_state_cb,
	                                  .file_version = rr_server_ext_file_version,
	                                  .file_write = rr_server_ext_file_write,
	                                  .file_remove = rr_server_ext_file_remove,
	                                  .ctx = srv};
	rr_replay_config_t rcfg = {0};

	rcfg.log = srv->data.log;
	rcfg.meta_dir = srv->data.dir;
	rcfg.group_id = RR_SERVER_GROUP_ID;
	rcfg.topic_ops = &topic_ops;
	st = rr_replay_open(&rcfg, &srv->data.replay);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot open the saved state, status %d (txlog_dir = %s)", (int) st,
		             srv->cfg.global.txlog_dir);
	} else {
		st = rr_server_settings_load(srv);

		if (st == RR_OK) {
			st = rr_server_prepared_setup(srv);

			if (st != RR_OK) {
				RR_LOG_ERROR(
				    "cannot reserve the message ids of the prepared transactions, status %d",
				    (int) st);
			}
		}

		if (st != RR_OK) {
			rr_replay_result_free(&srv->data.replay);
		} else {
			rr_srvcur_load(srv);
		}
	}

	return st;
}
