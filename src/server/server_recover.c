/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/platform/dir.h"
#include "ratchet/storage/metafile.h"
#include "server_clock_internal.h"
#include "server_index_internal.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

static void wake_server(void *ctx)
{
	rr_server_wake(ctx);
}

#ifdef RR_TEST_HOOKS
/* Any writer thread: the status of rr_server_test_writer_fail while it has runs left. */
static rr_status_t test_writer_fail(void *ctx)
{
	struct rr_server *srv = ctx;
	uint32_t n = atomic_load(&srv->test_writer_fail);

	while (n != 0) {
		if (atomic_compare_exchange_weak(&srv->test_writer_fail, &n, n - 1u)) {
			return (rr_status_t) atomic_load(&srv->test_writer_st);
		}
	}

	return RR_OK;
}

/* Any writer thread: the status of rr_server_test_table_fail while it has additions left. */
static rr_status_t test_table_fail(void *ctx)
{
	struct rr_server *srv = ctx;
	uint32_t n = atomic_load(&srv->test_table_fail);

	while (n != 0) {
		if (atomic_compare_exchange_weak(&srv->test_table_fail, &n, n - 1u)) {
			return (rr_status_t) atomic_load(&srv->test_table_st);
		}
	}

	return RR_OK;
}
#endif

/* Sync every folder from dir up to and including base, so that a new folder survives a crash. */
static rr_status_t sync_up(const char *dir, const char *base)
{
	char path[RR_PATH_MAX + 24];
	size_t base_len = strlen(base);
	size_t len = strlen(dir);
	rr_status_t st = len < sizeof(path) ? RR_OK : RR_ERR_INVALID;

	if (st == RR_OK) {
		memcpy(path, dir, len + 1);
	}

	while (st == RR_OK) {
		st = rr_dir_sync(path);

		char *slash = strrchr(path, '/');

		if (slash == NULL || (size_t) (slash - path) < base_len) {
			break;
		}

		*slash = '\0';
	}

	return st;
}

/* Make the folders of a data group. An install that was cut short has removed their contents. */
static rr_status_t make_folders(const rr_server_group_t *g)
{
	const rr_global_config_t *c = &g->srv->cfg.global;
	rr_status_t st = rr_dir_create_all(g->topics_dir);

	if (st == RR_OK) {
		st = sync_up(g->topics_dir, c->data_dir);
	}

	if (st == RR_OK && g->files_dir[0] != '\0') {
		st = rr_dir_create_all(g->files_dir);
	}

	if (st == RR_OK && g->files_dir[0] != '\0') {
		st = sync_up(g->files_dir, c->datadir);
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot make the folders of a group, status %d (data_dir = %s)", (int) st,
		             c->data_dir);
	}

	return st;
}

rr_status_t rr_server_recover_synced_index(const rr_server_group_t *g, uint64_t *index)
{
	rr_meta_t m;
	rr_status_t st = rr_meta_load(g->dir, g->id, &m);

	*index = st == RR_OK ? m.applied_index : 0;
	rr_meta_free(&m);

	if (st != RR_OK && st != RR_ERR_NOT_FOUND) {
		RR_LOG_ERROR("cannot read the saved state, status %d (txlog_dir = %s)", (int) st,
		             g->srv->cfg.global.txlog_dir);
		return st;
	}

	return RR_OK;
}

uint64_t rr_server_recover_marked_index(const rr_server_group_t *g)
{
	uint64_t seq = 0;
	uint64_t index = 0;

	return rr_txlog_mark_load(g->dir, g->id, &seq, &index) == RR_OK ? index : 0;
}

uint64_t rr_server_mark_interval_ms(const struct rr_server *srv)
{
	uint64_t ms = srv->cfg.global.synced_mark_interval_ms;

	return ms == RR_CONFIG_DURATION_OFF ? RR_FLUSHER_MARK_OFF : ms;
}

/* The store thread, or the tick of a manual store. */
static rr_status_t cold_read(void *ctx, uint64_t index, uint8_t *buf, size_t cap, size_t *used,
                             rr_txlog_entry_t *out)
{
	const rr_server_group_t *g = ctx;

	return rr_txlog_reader_read(g->cold_reader, index, buf, cap, used, out);
}

rr_status_t rr_server_recover(rr_server_group_t *g)
{
	struct rr_server *srv = g->srv;
	int n = snprintf(g->dir, sizeof(g->dir), "%s/%u", srv->cfg.global.txlog_dir, g->id);

	if (n < 0 || (size_t) n >= sizeof(g->dir)) {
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

	st = rr_srvsnap_install_cfg(g, &icfg, staging, sizeof(staging));

	/* The mark goes first: a crash after the wipe must not leave a mark with no saved state. */
	if (st == RR_OK && rr_snapshot_install_pending(&icfg)) {
		st = rr_srvheld_remove(srv, g->id);
		g->held_mark = false;
	}

	if (st == RR_OK) {
		st = rr_snapshot_install_recover(&icfg, &wiped);
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot clean up a cut-short snapshot install, status %d (data_dir = %s)",
		             (int) st, srv->cfg.global.data_dir);

		return st;
	}

	st = make_folders(g);

	if (st != RR_OK) {
		return st;
	}

	rr_txlog_config_t lcfg = {0};

	lcfg.dir = g->dir;
	lcfg.group_id = g->id;
	lcfg.file_bytes = srv->cfg.global.txlog_file_bytes;
	lcfg.kek = srv->has_kek ? srv->kek : NULL;
	st = rr_server_recover_synced_index(g, &lcfg.synced_through);

	if (st != RR_OK) {
		return st;
	}

	st = rr_txlog_open(&lcfg, &g->log);

	if (st != RR_OK) {
		RR_LOG_ERROR(
		    "cannot open the transaction log, status %d (group %u, synced through entry "
		    "%llu, synced mark at entry %llu, txlog_dir = %s, file_encryption_enabled = %s)",
		    (int) st, (unsigned) g->id, (unsigned long long) lcfg.synced_through,
		    (unsigned long long) rr_server_recover_marked_index(g), srv->cfg.global.txlog_dir,
		    srv->cfg.global.encryption_enabled ? "true" : "false");
		return st;
	}

	/* Topics come from the checkpoint and the TOPIC_ATTACH entries after it. */
	rr_apply_topic_ops_t topic_ops = {.open_topic = rr_server_open_topic,
	                                  .roll = rr_server_roll_segment,
	                                  .detach = rr_server_detach_files,
	                                  .drop = rr_server_drop_topic,
	                                  .drop_files = rr_server_drop_files,
	                                  .scan_ids = rr_server_scan_ids,
	                                  .start_seal = rr_srvidx_seal,
	                                  .ext_blob_write = rr_server_ext_blob_write,
	                                  .ext_blob_remove = rr_server_ext_blob_remove,
	                                  .ext_blob_read = rr_server_ext_blob_read,
	                                  .ext_state = rr_server_ext_state_cb,
	                                  .ctx = g,
	                                  .rolled = rr_server_rolled_segment,
	                                  .checkpoint_fill = rr_server_checkpoint_fill};
	rr_replay_config_t rcfg = {0};

	rcfg.log = g->log;
	rcfg.meta_dir = g->dir;
	rcfg.group_id = g->id;
	rcfg.topic_ops = &topic_ops;
	rcfg.segment_buf = srv->segment_buf;
	st = rr_replay_open(&rcfg, &g->replay);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot open the saved state, status %d (txlog_dir = %s)", (int) st,
		             srv->cfg.global.txlog_dir);
	} else {
		rr_apply_writeback_set_bytes(g->replay.apply, srv->cfg.global.segment_writeback_bytes);
		st = rr_server_prepared_setup(g);

		if (st != RR_OK) {
			RR_LOG_ERROR("cannot reserve the message ids of the prepared transactions, status %d",
			             (int) st);
		}

		if (st == RR_OK) {
			rr_apply_writers_config_t wcfg = {.count = srv->cfg.global.writer_threads,
			                                  .wake = wake_server,
			                                  .ctx = srv,
			                                  .now = rr_srvclock_us};

			rr_apply_store_config_t scfg = {.wake = wake_server,
			                                .ctx = srv,
			                                .save = rr_server_checkpoint_save,
			                                .save_ctx = g,
			                                .cold_read = cold_read,
			                                .cold_ctx = g,
			                                .now = rr_srvclock_us};

#ifdef RR_TEST_HOOKS
			/* Tests tick the server by hand: the tick stores and writes the queued runs. */
			wcfg.manual = !srv->test_real_threads;
			wcfg.test_fail = test_writer_fail;
			wcfg.test_table_fail = test_table_fail;
			scfg.manual = !srv->test_real_threads;
			scfg.ring_entries = srv->test_store_ring;
#endif
			rr_apply_set_ext_role(g->replay.apply, g->id, rr_srvext_role(g));
			st = rr_txlog_reader_open(g->dir, g->id, srv->has_kek ? srv->kek : NULL,
			                          &g->cold_reader);

			if (st == RR_OK) {
				st = rr_apply_writers_start(g->replay.apply, &wcfg);
			}

			if (st == RR_OK) {
				st = rr_apply_store_start(g->replay.apply, &scfg);
			}
		}

		if (st != RR_OK) {
			rr_replay_result_free(&g->replay);
			rr_txlog_reader_close(g->cold_reader);
			g->cold_reader = NULL;
		} else {
			rr_srvcur_load(g);
		}
	}

	return st;
}
