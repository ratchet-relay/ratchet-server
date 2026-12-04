#include <stdio.h>

#include "ratchet/core/log.h"
#include "server_state_internal.h"

rr_status_t rr_server_cluster_open(struct rr_server *srv)
{
	rr_server_group_t *g = &srv->cluster;
	int n = snprintf(g->dir, sizeof(g->dir), "%s/%u", srv->cfg.global.txlog_dir,
	                 RR_SERVER_CLUSTER_GROUP_ID);

	g->srv = srv;
	g->id = RR_SERVER_CLUSTER_GROUP_ID;

	if (n < 0 || (size_t) n >= sizeof(g->dir)) {
		return RR_ERR_INVALID;
	}

	rr_txlog_config_t lcfg = {0};

	lcfg.dir = g->dir;
	lcfg.group_id = g->id;
	lcfg.file_bytes = srv->cfg.global.cluster_txlog_file_bytes;
	lcfg.kek = srv->has_kek ? srv->kek : NULL;

	rr_status_t st = rr_txlog_open(&lcfg, &g->log);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot open the cluster group log, status %d (txlog_dir = %s)", (int) st,
		             srv->cfg.global.txlog_dir);
		return st;
	}

	rr_replay_config_t rcfg = {0};

	rcfg.log = g->log;
	rcfg.meta_dir = g->dir;
	rcfg.group_id = g->id;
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

void rr_server_cluster_close(struct rr_server *srv)
{
	rr_server_group_t *g = &srv->cluster;

	if (g->log == NULL) {
		return;
	}

	rr_status_t st = rr_meta_save(g->dir, &g->replay.meta);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot save the state of the cluster group, status %d (txlog_dir = %s)",
		             (int) st, srv->cfg.global.txlog_dir);
	}

	rr_replay_result_free(&g->replay);
	rr_txlog_close(g->log);
	g->log = NULL;
}
