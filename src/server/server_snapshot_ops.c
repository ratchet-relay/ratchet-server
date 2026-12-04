#include "ratchet/core/log.h"
#include "ratchet/platform/clock.h"
#include "ratchet/server/server.h"
#include "ratchet/server/snapshot_install.h"
#include "ratchet/server/snapshot_recv.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

/* A refusal repeats every second while the leader retries: log it once per 30 s. */
#define REFUSE_LOG_US (30ull * 1000000ull)

static void log_refusal(struct rr_server *srv, const char *why)
{
	uint64_t now = 0;

	if (rr_clock_monotonic_us(&now) != RR_OK ||
	    (srv->snap_refuse_us != 0 && now - srv->snap_refuse_us < REFUSE_LOG_US)) {
		return;
	}

	srv->snap_refuse_us = now;
	RR_LOG_ERROR("a snapshot from the leader is refused: %s (data_dir = %s, txlog_dir = %s)", why,
	             srv->cfg.global.data_dir, srv->cfg.global.txlog_dir);
}

/* The installed state replaces nothing: a node with data must be wiped and join again. */
static bool node_is_empty(const struct rr_server *srv)
{
	return srv->data.log != NULL && srv->data.replay.apply != NULL && srv->data.replay.meta.applied_index == 0 &&
	       srv->data.replay.meta.topic_count == 0 && rr_txlog_last_index(srv->data.log) == 0;
}

void rr_srvsnap_recv_drop(struct rr_server *srv)
{
	rr_snapshot_install_cfg_t ic;
	char staging[1024];

	rr_snapshot_recv_close(srv->snap_recv);
	srv->snap_recv = NULL;

	if (rr_srvsnap_install_cfg(srv, &ic, staging, sizeof(staging)) == RR_OK) {
		rr_snapshot_recv_wipe(staging);
	}
}

rr_status_t rr_server_snapshot_store(void *ctx, uint64_t index, uint64_t offset,
                                     const uint8_t *data, size_t len, bool last)
{
	struct rr_server *srv = ((rr_server_group_t *) ctx)->srv;
	rr_status_t st = RR_OK;

	if (offset == 0) {
		rr_snapshot_install_cfg_t ic;
		char staging[1024];

		if (!node_is_empty(srv)) {
			log_refusal(srv, "this node holds data: wipe it and let it join again");

			return RR_ERR_CONFLICT;
		}

		rr_srvsnap_recv_drop(srv);
		st = rr_srvsnap_install_cfg(srv, &ic, staging, sizeof(staging));

		if (st == RR_OK) {
			st = rr_snapshot_recv_open(staging, RR_SERVER_GROUP_ID, srv->has_kek ? srv->kek : NULL,
			                           &srv->snap_recv);
		}

		if (st != RR_OK) {
			return st;
		}

		RR_LOG_INFO("receiving the snapshot at index %llu", (unsigned long long) index);
	}

	if (srv->snap_recv == NULL) {
		return RR_ERR_CONFLICT;
	}

	st = rr_snapshot_recv_feed(srv->snap_recv, offset, data, len, last);

	if (st != RR_OK) {
		log_refusal(srv, "the stream was refused");
		rr_srvsnap_recv_drop(srv);
	}

	return st;
}

void rr_server_snapshot_clear(void *ctx)
{
	rr_srvsnap_recv_drop(((rr_server_group_t *) ctx)->srv);
}

rr_status_t rr_server_snapshot_load(void *ctx, uint64_t index, uint64_t term,
                                    rr_consensus_member_t *members, size_t max, size_t *count)
{
	struct rr_server *srv = ((rr_server_group_t *) ctx)->srv;
	rr_snapshot_install_cfg_t ic;
	char staging[1024];

	if (srv->snap_recv == NULL || !rr_snapshot_recv_done(srv->snap_recv) ||
	    rr_snapshot_recv_index(srv->snap_recv) != index ||
	    rr_snapshot_recv_term(srv->snap_recv) != term ||
	    rr_srvsnap_install_cfg(srv, &ic, staging, sizeof(staging)) != RR_OK) {
		log_refusal(srv, "the stream does not match the snapshot");
		rr_srvsnap_recv_drop(srv);

		return RR_ERR_CONFLICT;
	}

	rr_status_t st = rr_snapshot_verify(staging, rr_snapshot_recv_meta(srv->snap_recv),
	                                    srv->has_kek ? srv->kek : NULL);

	rr_snapshot_recv_close(srv->snap_recv);
	srv->snap_recv = NULL;

	if (st != RR_OK) {
		log_refusal(srv, "the snapshot did not verify");
		rr_srvsnap_recv_drop(srv);

		return st;
	}

	st = rr_server_snapshot_install(srv, staging, index, term, members, max, count);

	if (st != RR_OK) {
		return RR_ERR_IO;
	}

	RR_LOG_INFO("installed the snapshot at index %llu", (unsigned long long) index);

	return RR_OK;
}
