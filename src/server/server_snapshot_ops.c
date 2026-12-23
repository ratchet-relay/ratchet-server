/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/log.h"
#include "ratchet/server/server.h"
#include "ratchet/server/snapshot_install.h"
#include "ratchet/server/snapshot_recv.h"
#include "server_clock_internal.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

/* A refusal repeats every second while the leader retries: log it once per 30 s. */
#define REFUSE_LOG_US (30ull * 1000000ull)

static void log_refusal(rr_server_group_t *g, const char *why)
{
	const struct rr_server *srv = g->srv;
	uint64_t now = 0;

	if (rr_srvclock_us(&now) != RR_OK ||
	    (g->snap_refuse_us != 0 && now - g->snap_refuse_us < REFUSE_LOG_US)) {
		return;
	}

	g->snap_refuse_us = now;
	RR_LOG_ERROR("a snapshot from the leader is refused: %s (data_dir = %s, txlog_dir = %s)", why,
	             srv->cfg.global.data_dir, srv->cfg.global.txlog_dir);
}

/* The installed state replaces nothing: a node with data must be wiped and join again. */
static bool group_is_empty(const rr_server_group_t *g)
{
	return g->log != NULL && g->replay.apply != NULL && g->replay.meta.applied_index == 0 &&
	       g->replay.meta.topic_count == 0 && rr_txlog_last_index(g->log) == 0;
}

void rr_srvsnap_recv_drop(rr_server_group_t *g)
{
	rr_snapshot_install_cfg_t ic;
	rr_srvsnap_paths_t paths;

	rr_snapshot_recv_close(g->snap_recv);
	g->snap_recv = NULL;

	if (rr_srvsnap_install_cfg(g, &ic, &paths) != RR_OK) {
		return;
	}

	rr_snapshot_recv_wipe(ic.staging);

	if (ic.topics_staging != NULL) {
		rr_snapshot_recv_wipe(ic.topics_staging);
	}
}

rr_status_t rr_srvsnap_store(rr_server_group_t *g, uint64_t index, uint64_t offset,
                             const uint8_t *data, size_t len, bool last)
{
	const struct rr_server *srv = g->srv;
	rr_status_t st = RR_OK;

	if (offset == 0) {
		rr_snapshot_install_cfg_t ic;
		rr_srvsnap_paths_t paths;

		if (g->held_out) {
			log_refusal(g, "this node lost its copy of the group: wipe it and let it join again");

			return RR_ERR_CONFLICT;
		}

		if (!group_is_empty(g)) {
			log_refusal(g, "this node holds data: wipe it and let it join again");

			return RR_ERR_CONFLICT;
		}

		rr_srvsnap_recv_drop(g);
		st = rr_srvsnap_install_cfg(g, &ic, &paths);

		if (st == RR_OK) {
			st = rr_snapshot_recv_open(ic.staging, ic.topics_staging, g->id,
			                           srv->has_kek ? srv->kek : NULL, &g->snap_recv);
		}

		if (st != RR_OK) {
			return st;
		}

		RR_LOG_INFO("receiving the snapshot at index %llu", (unsigned long long) index);
	}

	if (g->snap_recv == NULL) {
		return RR_ERR_CONFLICT;
	}

	st = rr_snapshot_recv_feed(g->snap_recv, offset, data, len, last);

	if (st != RR_OK) {
		log_refusal(g, "the stream was refused");
		rr_srvsnap_recv_drop(g);
	}

	return st;
}

/*
 * The staged meta.mta is the one of the leader: keep the own row of this node, which the checkpoint
 * of the leader may predate. vote.mta is not part of the install.
 */
static rr_status_t keep_own_state(const rr_server_group_t *g, const char *staging)
{
	rr_consensus_member_t own[RR_CONSENSUS_MEMBERS_MAX];
	uint32_t self = g->srv->cfg.global.node_id;
	size_t n = rr_consensus_members(g->consensus, own, RR_CONSENSUS_MEMBERS_MAX);
	bool listed = false;
	rr_meta_t m;
	rr_status_t st = rr_meta_load(staging, g->id, &m);

	if (st != RR_OK) {
		return st;
	}

	for (size_t i = 0; i < m.member_count; i++) {
		listed = listed || m.members[i].id == self;
	}

	for (size_t i = 0; i < n && !listed && m.member_count < RR_META_MEMBERS_MAX; i++) {
		if (own[i].id == (int32_t) self) {
			rr_server_member_to_meta(&own[i], &m.members[m.member_count++]);
			listed = true;
		}
	}

	st = rr_meta_save(staging, &m);
	rr_meta_free(&m);

	return st;
}

rr_status_t rr_srvsnap_load(rr_server_group_t *g, uint64_t index, uint64_t term,
                            rr_consensus_member_t *members, size_t max, size_t *count)
{
	struct rr_server *srv = g->srv;
	rr_snapshot_install_cfg_t ic;
	rr_srvsnap_paths_t paths;

	if (g->snap_recv == NULL || !rr_snapshot_recv_done(g->snap_recv) ||
	    rr_snapshot_recv_index(g->snap_recv) != index ||
	    rr_snapshot_recv_term(g->snap_recv) != term ||
	    rr_srvsnap_install_cfg(g, &ic, &paths) != RR_OK) {
		log_refusal(g, "the stream does not match the snapshot");
		rr_srvsnap_recv_drop(g);

		return RR_ERR_CONFLICT;
	}

	/* The topics of the cluster group are definitions: there are no files to check. */
	rr_status_t st =
	    g->id == RR_GROUP_CLUSTER_ID
	        ? RR_OK
	        : rr_snapshot_verify(ic.topics_staging, rr_snapshot_recv_meta(g->snap_recv),
	                             srv->has_kek ? srv->kek : NULL);

	rr_snapshot_recv_close(g->snap_recv);
	g->snap_recv = NULL;

	if (st == RR_OK) {
		st = keep_own_state(g, ic.staging);
	}

	uint64_t floor = g->vote.join_floor;

	/* The next append says how far the log was committed. Until then no group is founded here. */
	if (st == RR_OK && g->id == RR_GROUP_CLUSTER_ID) {
		g->vote.join_floor = UINT64_MAX;
		st = rr_vote_save(g->dir, &g->vote);
	}

	if (st != RR_OK) {
		g->vote.join_floor = floor;
		log_refusal(g, "the snapshot did not verify");
		rr_srvsnap_recv_drop(g);

		return st;
	}

	st = g->id == RR_GROUP_CLUSTER_ID
	         ? rr_server_cluster_install(srv, ic.staging, index, term, members, max, count)
	         : rr_srvsnap_install(g, ic.staging, index, term, members, max, count);

	/* A failed install keeps the old log, so it keeps the old floor too. */
	if (st != RR_OK && g->vote.join_floor != floor) {
		g->vote.join_floor = floor;

		if (rr_vote_save(g->dir, &g->vote) != RR_OK) {
			RR_LOG_ERROR("cannot put the join floor back after a failed snapshot install: until "
			             "the next append sets it, this node gives no vote and founds no group "
			             "(group = %u)",
			             (unsigned) g->id);
		}
	}

	if (st != RR_OK) {
		return RR_ERR_IO;
	}

	RR_LOG_INFO("installed the snapshot at index %llu (group = %u)", (unsigned long long) index,
	            (unsigned) g->id);

	return RR_OK;
}

rr_status_t rr_server_snapshot_store(rr_server_t *srv, uint32_t group_id, uint64_t index,
                                     uint64_t offset, const uint8_t *data, size_t len, bool last)
{
	rr_server_group_t *g = rr_server_group_find_data(srv, group_id);

	if (g == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	return rr_srvsnap_store(g, index, offset, data, len, last);
}

void rr_server_snapshot_clear(rr_server_t *srv, uint32_t group_id)
{
	rr_server_group_t *g = rr_server_group_find_data(srv, group_id);

	if (g != NULL) {
		rr_srvsnap_recv_drop(g);
	}
}

rr_status_t rr_server_snapshot_load(rr_server_t *srv, uint32_t group_id, uint64_t index,
                                    uint64_t term, rr_consensus_member_t *members, size_t max,
                                    size_t *count)
{
	rr_server_group_t *g = rr_server_group_find_data(srv, group_id);

	if (g == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	return rr_srvsnap_load(g, index, term, members, max, count);
}
