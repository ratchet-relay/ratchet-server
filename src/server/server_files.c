/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/log.h"
#include "ratchet/storage/txlog.h"
#include "server_state_internal.h"

/* A socket and both ends of a wake pipe. A client has the pipe only while it consumes. */
#define FILES_PER_CONNECTION 3u
/* Listener, log file, pid file, checkpoints, index reads, new log files. A guess, not measured. */
#define FILES_RESERVE 64u

static uint64_t group_files(const rr_server_group_t *g)
{
	return g->seg_count + (g->log != NULL ? rr_txlog_file_count(g->log) : 0);
}

rr_status_t rr_server_files_check(const struct rr_server *srv, uint64_t limit)
{
	const rr_global_config_t *c = &srv->cfg.global;
	uint64_t connections = (uint64_t) c->max_connections + c->reserved_monitor_connections +
	                       c->reserved_admin_connections + RR_CONSENSUS_PEERS_MAX;
	uint64_t need = connections * FILES_PER_CONNECTION + group_files(&srv->cluster) + FILES_RESERVE;

	for (const rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		need += group_files(g);
	}

	if (need > limit) {
		RR_LOG_ERROR(
		    "the open file limit of the process is too low: it is %llu and this node needs "
		    "%llu (max_connections = %u). Raise the hard limit (ulimit -Hn, or "
		    "LimitNOFILE in systemd) or lower max_connections",
		    (unsigned long long) limit, (unsigned long long) need, (unsigned) c->max_connections);
		return RR_ERR_LIMIT;
	}

	RR_LOG_INFO("open files (limit = %llu, needed = %llu)", (unsigned long long) limit,
	            (unsigned long long) need);
	return RR_OK;
}
