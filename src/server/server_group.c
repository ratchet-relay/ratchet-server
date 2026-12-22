/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/assert.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/platform/dir.h"
#include "ratchet/txn/apply.h"
#include "server_client_internal.h"
#include "server_clock_internal.h"
#include "server_index_internal.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

#define OPEN_RETRY_US 5000000ull

/* A failed group that still waits for its checkpoint: an ERROR each second after the first. */
#define CLOSE_WARN_US 1000000ull

void rr_server_group_init(struct rr_server *srv, rr_server_group_t *g, uint32_t id)
{
	const rr_global_config_t *c = &srv->cfg.global;

	g->srv = srv;
	g->id = id;
	rr_vote_init(&g->vote, id);
	snprintf(g->topics_dir, sizeof(g->topics_dir), "%s/%u", c->data_dir, (unsigned) id);

	if (c->datadir[0] != '\0') {
		snprintf(g->files_dir, sizeof(g->files_dir), "%s/groups/%u", c->datadir, (unsigned) id);
	}
}

void rr_server_group_link(struct rr_server *srv, rr_server_group_t *g)
{
	rr_server_group_t **at = &srv->groups;

	while (*at != NULL && (*at)->id < g->id) {
		at = &(*at)->next;
	}

	g->next = *at;
	*at = g;
}

rr_server_group_t *rr_server_group_find_data(struct rr_server *srv, uint32_t id)
{
	rr_server_group_t *g = srv->groups;

	while (g != NULL && g->id != id) {
		g = g->next;
	}

	return g;
}

const rr_server_group_t *rr_server_group_find_data_const(const struct rr_server *srv, uint32_t id)
{
	const rr_server_group_t *g = srv->groups;

	while (g != NULL && g->id != id) {
		g = g->next;
	}

	return g;
}

const rr_server_group_t *rr_server_group_find_const(const struct rr_server *srv, uint32_t id)
{
	return id == RR_GROUP_CLUSTER_ID ? &srv->cluster : rr_server_group_find_data_const(srv, id);
}

rr_server_group_t *rr_server_group_find(struct rr_server *srv, uint32_t id)
{
	return id == RR_GROUP_CLUSTER_ID ? &srv->cluster : rr_server_group_find_data(srv, id);
}

const char *rr_server_group_name(const struct rr_server *srv, uint32_t id)
{
	if (id == RR_GROUP_CLUSTER_ID) {
		return RR_GROUP_CLUSTER_NAME;
	}

	const rr_meta_group_t *row = rr_apply_group_row(srv->cluster.replay.apply, id);

	return row != NULL ? row->name : "";
}

rr_status_t rr_server_group_found(struct rr_server *srv, uint32_t id, uint64_t index)
{
	char dir[RR_PATH_MAX + 16];
	rr_consensus_member_t live[RR_CONSENSUS_MEMBERS_MAX];
	size_t n = rr_consensus_members(srv->cluster.consensus, live, RR_CONSENSUS_MEMBERS_MAX);
	uint64_t changed = 0;
	const rr_group_place_t *place = rr_srvmember_place(srv, id, &changed);
	rr_group_members_t want;
	rr_meta_t m;

	if (place == NULL) {
		return RR_OK;
	}

	rr_group_place_effective(place, rr_apply_members(srv->cluster.replay.apply), &want);

	if (rr_group_members_find(&want, srv->cfg.global.node_id) < 0 ||
	    index <= srv->cluster.vote.join_floor) {
		return RR_OK;
	}

	if (snprintf(dir, sizeof(dir), "%s/%u", srv->cfg.global.txlog_dir, (unsigned) id) >=
	    (int) sizeof(dir)) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_meta_load(dir, id, &m);

	/* A restart applies the entry again: the group keeps the state it has, or has lost. */
	if (st != RR_ERR_NOT_FOUND || rr_srvheld_present(srv, id)) {
		rr_meta_free(&m);
		return st == RR_ERR_NOT_FOUND ? RR_OK : st;
	}

	/* The addresses come from the cluster member list. */
	for (size_t i = 0; i < n && i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		int at = rr_group_members_find(&want, (uint32_t) live[i].id);

		if (at < 0) {
			continue;
		}

		rr_meta_member_t *out = &m.members[m.member_count++];

		rr_server_member_to_meta(&live[i], out);
		out->voting = (uint8_t) (((uint32_t) want.voters >> (uint32_t) at) & 1u);
		out->read_only = out->voting != 0 ? 0 : 1;
	}

	m.members_index = srv->cluster.members_index;
	st = rr_dir_create_all(dir);

	if (st == RR_OK) {
		st = rr_dir_sync(srv->cfg.global.txlog_dir);
	}

	/* The vote file goes first: a saved member list with no vote file is a lost copy. */
	rr_vote_t vote;

	rr_vote_init(&vote, id);

	if (st == RR_OK) {
		st = rr_vote_load(dir, &vote);
		st = st == RR_ERR_NOT_FOUND ? rr_vote_save(dir, &vote) : st;
	}

	if (st == RR_OK) {
		st = rr_meta_save(dir, &m);
	}

	rr_meta_free(&m);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot save the members of a new group, status %d (group = %u, txlog_dir = "
		             "%s)",
		             (int) st, (unsigned) id, srv->cfg.global.txlog_dir);
	}

	return st;
}

/* Free everything that a group holds. Its files stay. */
static void discard(rr_server_group_t *g)
{
	rr_srvlease_destroy(g);
	rr_srvcur_destroy(g);
	rr_srvsnap_release(g);
	rr_srvsnap_recv_drop(g);

	/* The store reads a PREPARE through the flusher. */
	rr_apply_store_stop(g->replay.apply);

	if (g->flusher != NULL) {
		rr_flusher_stop(g->flusher);
	}

	/* Queued runs read their payload in the consensus window. */
	rr_apply_writers_stop(g->replay.apply);
	rr_srvtomb_clear(g);
	rr_consensus_destroy(g->consensus);
	rr_srvidx_drop_group(g);
	rr_replay_result_free(&g->replay);
	rr_server_close_segments(g);
	rr_txlog_reader_close(g->cold_reader);
	rr_txlog_close(g->log);
	rr_free(g);
}

static void unlink_group(rr_server_group_t **head, const rr_server_group_t *g)
{
	rr_server_group_t **link = head;

	while (*link != NULL && *link != g) {
		link = &(*link)->next;
	}

	RR_ASSERT(*link == g);
	*link = g->next;
}

rr_status_t rr_server_group_close(rr_server_group_t *g)
{
	struct rr_server *srv = g->srv;
	uint32_t id = g->id;

	if (g == &srv->cluster) {
		return RR_ERR_INVALID;
	}

	/* A closing group ended its subscriptions and transactions when it moved to the list. */
	if (g->closing) {
		unlink_group(&srv->closing, g);
	} else {
		unlink_group(&srv->groups, g);
		rr_srvsub_close_group(g);
		rr_srvtxn_close_group(g);
	}

	discard(g);
	rr_server_ext_refresh(srv);
	RR_LOG_INFO("group closed (group = %u)", (unsigned) id);
	return RR_OK;
}

static rr_status_t open_group(struct rr_server *srv, uint32_t id)
{
	rr_server_group_t *g = RR_NEW(RR_MEM_MISC, rr_server_group_t);

	if (g == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_server_group_init(srv, g, id);
	rr_srvsnap_stage_wipe(g);

	rr_status_t st = rr_srvcur_init(g);

	if (st == RR_OK) {
		st = rr_srvlease_init(g);
	}

	if (st == RR_OK) {
		st = rr_server_recover(g);
	}

	if (st == RR_OK) {
		rr_server_sweep_dead_topics(g);
		st = rr_server_start_group(g);
	}

	if (st != RR_OK) {
		discard(g);
		return st;
	}

	rr_server_group_link(srv, g);
	rr_srvext_apply_role(g);
	rr_apply_ext_restore(g->replay.apply);
	rr_apply_ext_check(g->replay.apply);
	rr_server_ext_sync(g);
	RR_LOG_INFO("group opened (group = %u)", (unsigned) id);
	return RR_OK;
}

/* The copy is not rebuilt from the others: its vote and what it acknowledged are gone with it. */
static void refuse_lost(struct rr_server *srv, uint32_t id)
{
	const rr_global_config_t *c = &srv->cfg.global;
	uint64_t now = 0;

	if (c->server_role == RR_ROLE_STANDALONE) {
		RR_LOG_ERROR("this node held a copy of a group and its saved state is gone, so the group "
		             "is not opened here: a standalone node has no other copy, restore the "
		             "folders of the group from a backup (group = %u, txlog_dir = %s, data_dir = "
		             "%s, datadir = %s)",
		             (unsigned) id, c->txlog_dir, c->data_dir, c->datadir);
	} else {
		RR_LOG_ERROR("this node held a copy of a group and its saved state is gone, so the group "
		             "is not opened here: run rr_cluster drop-node for this node, remove its "
		             "txlog_dir, data_dir and datadir, then add it again (group = %u, txlog_dir = "
		             "%s, data_dir = %s, datadir = %s)",
		             (unsigned) id, c->txlog_dir, c->data_dir, c->datadir);
	}

	srv->group_retry_us = rr_srvclock_us(&now) == RR_OK ? now + OPEN_RETRY_US : 0;
}

/* The reason of a failure that does not clear while the node runs, or NULL for one that can. */
static const char *lasting_reason(rr_status_t st)
{
	switch (st) {
		case RR_ERR_CORRUPT:
			return "a saved file is damaged or data that it names is missing";
		case RR_ERR_INVALID:
			return "a setting does not fit the saved files, or a saved file is from another format "
			       "version";
		case RR_ERR_EXISTS:
			return "the folder of a topic holds the files of another topic";
		default:
			return NULL;
	}
}

static bool open_held(const struct rr_server *srv, uint32_t id)
{
	for (uint32_t i = 0; i < srv->open_held_count; i++) {
		if (srv->open_held[i] == id) {
			return true;
		}
	}

	return false;
}

/* Ids are never reused: a held id is dropped once its row has left the group table. */
static void prune_held(struct rr_server *srv)
{
	const rr_apply_t *cl = srv->cluster.replay.apply;
	uint32_t n = 0;

	for (uint32_t i = 0; i < srv->open_held_count; i++) {
		if (rr_apply_group_row(cl, srv->open_held[i]) != NULL) {
			srv->open_held[n++] = srv->open_held[i];
		}
	}

	srv->open_held_count = n;
}

static void hold_id(struct rr_server *srv, uint32_t id)
{
	/* Every held id has a row and no row is held twice, so the table bounds the count. */
	RR_ASSERT(srv->open_held_count < RR_META_GROUPS_MAX);
	srv->open_held[srv->open_held_count++] = id;
}

static void hold_out(struct rr_server *srv, uint32_t id, rr_status_t st, const char *reason)
{
	const rr_global_config_t *c = &srv->cfg.global;

	hold_id(srv, id);
	RR_LOG_ERROR("cannot open a group, status %d, and the failure does not clear while rrd runs: "
	             "%s. The group is held out on this node until rrd restarts: fix the cause and "
	             "restart rrd, or repair this copy as a lost copy (group = %u, "
	             "file_encryption_enabled = %s, txlog_dir = %s, data_dir = %s, datadir = %s)",
	             (int) st, reason, (unsigned) id, c->encryption_enabled ? "true" : "false",
	             c->txlog_dir, c->data_dir, c->datadir);
}

rr_status_t rr_server_group_fail(rr_server_group_t *g, rr_status_t st, bool log)
{
	struct rr_server *srv = g->srv;
	const rr_global_config_t *c = &srv->cfg.global;

	if (g == &srv->cluster || (st != RR_ERR_CORRUPT && st != RR_ERR_IO)) {
		return st;
	}

	if (log && g->failed == RR_OK) {
		RR_LOG_ERROR("the consensus of a running group failed, status %d. The group is held out "
		             "on this node until rrd restarts: fix the cause and restart rrd, or repair "
		             "this copy as a lost copy (group = %u, txlog_dir = %s, data_dir = %s)",
		             (int) st, (unsigned) g->id, c->txlog_dir, c->data_dir);
	}

	g->failed = st;
	return RR_OK;
}

/* Refused at once; closed by close_waiting once the checkpoint tick has saved what it applied. */
static void start_closing(struct rr_server *srv, rr_server_group_t *g)
{
	uint64_t now = 0;

	if (rr_srvclock_us(&now) != RR_OK) {
		now = 0;
	}

	hold_id(srv, g->id);
	unlink_group(&srv->groups, g);
	rr_srvsub_close_group(g);
	rr_srvtxn_close_group(g);
	g->closing = true;
	g->ckpt_now = true;
	g->close_since_us = now;
	g->close_warn_us = now;
	g->next = srv->closing;
	srv->closing = g;
}

static void close_waiting(struct rr_server *srv)
{
	rr_server_group_t *g = srv->closing;
	uint64_t now = 0;
	bool timed = rr_srvclock_us(&now) == RR_OK;

	while (g != NULL) {
		rr_server_group_t *next = g->next;
		uint32_t id = g->id;

		if (g->ckpt_pending || g->ckpt_now) {
			if (timed && now - g->close_since_us >= CLOSE_WARN_US &&
			    now - g->close_warn_us >= CLOSE_WARN_US) {
				g->close_warn_us = now;
				RR_LOG_ERROR("a group that is held out still waits for its checkpoint after %llu "
				             "s, so it stays open on this node (group = %u, data_dir = %s)",
				             (unsigned long long) ((now - g->close_since_us) / 1000000u),
				             (unsigned) id, srv->cfg.global.data_dir);
			}

			g = next;
			continue;
		}

		if (rr_consensus_applied_index(g->consensus) != g->replay.meta.applied_index) {
			RR_LOG_ERROR("the checkpoint of a group that is held out failed: the next start "
			             "replays its log since the last checkpoint (group = %u)",
			             (unsigned) id);
		}

		if (rr_server_group_close(g) != RR_OK) {
			RR_LOG_WARN("a failed group was not closed (group = %u)", (unsigned) id);
		}

		g = next;
	}
}

void rr_server_group_close_failed(struct rr_server *srv)
{
	close_waiting(srv);

	rr_server_group_t *g = srv->groups;

	while (g != NULL) {
		rr_server_group_t *next = g->next;

		if (g->failed == RR_ERR_CORRUPT) {
			start_closing(srv, g);
		} else if (g->failed != RR_OK) {
			uint32_t id = g->id;

			hold_id(srv, id);

			if (rr_server_group_close(g) != RR_OK) {
				RR_LOG_WARN("a failed group was not closed (group = %u)", (unsigned) id);
			}
		}

		g = next;
	}
}

void rr_server_group_open_all(struct rr_server *srv)
{
	const rr_apply_t *cl = srv->cluster.replay.apply;
	bool retry = false;
	uint64_t now = 0;

	if (srv->cluster.held_out) {
		refuse_lost(srv, srv->cluster.id);
	}

	/* Before it, a joiner's member list is its join-time list, so a row can name it wrongly. */
	if (!rr_srvfounding_applied(srv)) {
		return;
	}

	prune_held(srv);

	bool behind = rr_consensus_applied_index(srv->cluster.consensus) < srv->cluster.vote.join_floor;

	for (size_t i = 0; i < rr_apply_group_count(cl); i++) {
		uint32_t id = rr_apply_group_at(cl, i)->id;
		/* A copy that is not listed opens too: the tick decides with its replayed Raft view. */
		bool open = rr_server_group_find_data(srv, id) != NULL ||
		            (!rr_srvmember_listed(srv, id, srv->cfg.global.node_id) &&
		             !rr_server_group_has_copy(srv, id));

#ifdef RR_TEST_HOOKS
		open = open || id == atomic_load(&srv->test_hold);
#endif

		if (open || open_held(srv, id)) {
			continue;
		}

		if (rr_srvheld_lost(srv, id)) {
			refuse_lost(srv, id);
			continue;
		}

		/* Below the join floor the cluster state lacks members that a new copy needs. */
		if (behind && !rr_server_group_has_copy(srv, id)) {
			continue;
		}

		/* A group that does not open stays closed, so it holds back no other group. */
		rr_status_t st = open_group(srv, id);

		if (st == RR_OK) {
			continue;
		}

		const char *reason = lasting_reason(st);

		if (reason != NULL) {
			hold_out(srv, id, st, reason);
		} else {
			RR_LOG_ERROR("cannot open a group, status %d: tried again in 5 s (group = %u)",
			             (int) st, (unsigned) id);
			retry = true;
		}
	}

	if (retry) {
		srv->group_retry_us = rr_srvclock_us(&now) == RR_OK ? now + OPEN_RETRY_US : 0;
	}
}

rr_status_t rr_server_group_tick(struct rr_server *srv)
{
	uint64_t now = 0;

#ifdef RR_TEST_HOOKS
	rr_server_group_t *closing =
	    rr_server_group_find_data(srv, atomic_exchange(&srv->test_close, 0));

	if (closing != NULL && rr_server_group_close(closing) != RR_OK) {
		RR_LOG_WARN("a group was not closed (group = %u)", (unsigned) closing->id);
	}
#endif

	if (srv->group_retry_us != 0 && (rr_srvclock_us(&now) != RR_OK || now < srv->group_retry_us)) {
		return RR_OK;
	}

	srv->group_retry_us = 0;

	rr_status_t st = rr_server_group_delete_dead(srv);

	if (st == RR_OK) {
		st = rr_server_group_delete_unlisted(srv);
	}

	if (st == RR_OK) {
		rr_server_group_open_all(srv);
	}

	if (st == RR_OK || st == RR_ERR_CORRUPT) {
		return st;
	}

	srv->group_retry_us = rr_srvclock_us(&now) == RR_OK ? now + OPEN_RETRY_US : 0;
	return RR_OK;
}

void rr_server_group_free_all(struct rr_server *srv)
{
	rr_server_group_t *g = srv->groups;

	while (g != NULL) {
		rr_server_group_t *next = g->next;

		rr_srvtomb_clear(g);
		rr_free(g);
		g = next;
	}

	srv->groups = NULL;
}
