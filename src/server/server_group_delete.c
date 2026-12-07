/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/platform/dir.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

#define GROUP_PATH_MAX (RR_PATH_MAX + 32)

/* Remove <base>/<prefix><id>. The removal is durable when this returns RR_OK. */
static rr_status_t remove_folder(const char *base, const char *prefix, uint32_t id)
{
	char path[GROUP_PATH_MAX];
	rr_path_kind_t kind = RR_PATH_OTHER;
	int n = snprintf(path, sizeof(path), "%s/%s%u", base, prefix, (unsigned) id);

	if (n < 0 || (size_t) n >= sizeof(path)) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_path_kind(path, &kind);

	if (st != RR_OK) {
		return st == RR_ERR_NOT_FOUND ? RR_OK : st;
	}

	rr_srvsnap_remove_tree(path);
	st = rr_path_kind(path, &kind);

	if (st == RR_ERR_NOT_FOUND) {
		*strrchr(path, '/') = '\0';
		return rr_dir_sync(path);
	}

	return st == RR_OK ? RR_ERR_IO : st;
}

/* The log folder goes last: the sweep at start finds a delete that was cut short by it. */
static void remove_files(const struct rr_server *srv, uint32_t id)
{
	const rr_global_config_t *c = &srv->cfg.global;
	rr_status_t st = remove_folder(c->data_dir, "", id);

	if (st == RR_OK && c->datadir[0] != '\0') {
		st = remove_folder(c->datadir, "groups/", id);
	}

	if (st == RR_OK && c->datadir[0] != '\0') {
		st = remove_folder(c->datadir, "snapshot-in-", id);
	}

	if (st == RR_OK) {
		st = remove_folder(c->txlog_dir, "", id);
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot remove the files of a deleted group, status %d: the next start tries "
		             "again (group = %u, data_dir = %s, datadir = %s, txlog_dir = %s)",
		             (int) st, (unsigned) id, c->data_dir, c->datadir, c->txlog_dir);
		return;
	}

	RR_LOG_INFO("group deleted (group = %u)", (unsigned) id);
}

static rr_status_t delete_group(struct rr_server *srv, uint32_t id)
{
	/* A restart must not find the group in the saved table: it would open what is left of it. */
	rr_status_t st = rr_server_cluster_checkpoint(srv);

	if (st != RR_OK) {
		return st;
	}

	rr_server_group_t *g = rr_server_group_find_data(srv, id);

	if (g != NULL) {
		/* The extensions hear of each topic: its TOPIC_DETACH entry may never come. */
		while (rr_apply_topic_count(g->replay.apply) > 0) {
			size_t left = rr_apply_topic_count(g->replay.apply);

			rr_apply_topic_remove(g->replay.apply, rr_apply_topic_id_at(g->replay.apply, 0));

			if (rr_apply_topic_count(g->replay.apply) == left) {
				break;
			}
		}

		st = rr_server_group_close(g);
	}

	if (st == RR_OK) {
		remove_files(srv, id);
	}

	return st;
}

rr_status_t rr_server_group_delete_dead(struct rr_server *srv)
{
	rr_server_group_t *g = srv->groups;
	rr_status_t st = RR_OK;

	while (g != NULL && st == RR_OK) {
		rr_server_group_t *next = g->next;

		if (rr_apply_group_deleted(srv->cluster.replay.apply, g->id)) {
			st = delete_group(srv, g->id);
		}

		g = next;
	}

	return st;
}

/* A removed node never applies its own removal, so its Raft view can keep it a voter for good. */
static bool votes_here(const rr_server_group_t *g)
{
	rr_consensus_member_t m[RR_CONSENSUS_MEMBERS_MAX];
	int32_t self = (int32_t) g->srv->cfg.global.node_id;

	if (rr_consensus_is_leader(g->consensus)) {
		return true;
	}

	size_t n = rr_consensus_members(g->consensus, m, RR_CONSENSUS_MEMBERS_MAX);

	n = n > RR_CONSENSUS_MEMBERS_MAX ? RR_CONSENSUS_MEMBERS_MAX : n;

	for (size_t i = 0; i < n; i++) {
		if (m[i].id == self) {
			return m[i].voting != 0;
		}
	}

	return false;
}

rr_status_t rr_server_group_delete_unlisted(struct rr_server *srv)
{
	const rr_consensus_t *cl = srv->cluster.consensus;
	uint64_t applied = cl != NULL ? rr_consensus_applied_index(cl) : 0;

	if (!rr_srvfounding_applied(srv) || (applied == srv->unlist_seen && !srv->unlist_held)) {
		return RR_OK;
	}

	rr_server_group_t *g = srv->groups;
	rr_status_t st = RR_OK;
	bool held = false;

	while (g != NULL && st == RR_OK) {
		rr_server_group_t *next = g->next;

		if (g->id == RR_GROUP_DEFAULT_ID ||
		    rr_srvmember_listed(srv, g->id, srv->cfg.global.node_id)) {
			g->unlist_warned = false;
		} else if (votes_here(g)) {
			if (!g->unlist_warned) {
				RR_LOG_WARN("the row no longer lists this node, but it is a voter or the leader "
				            "of the group: the copy is kept (group = %u)",
				            (unsigned) g->id);
				g->unlist_warned = true;
			}

			held = true;
		} else {
			RR_LOG_INFO("the row no longer lists this node: its copy is deleted (group = %u)",
			            (unsigned) g->id);
			st = delete_group(srv, g->id);
		}

		g = next;
	}

	if (st == RR_OK) {
		srv->unlist_seen = applied;
		srv->unlist_held = held;
	}

	return st;
}

static rr_status_t visit_log_folder(const char *name, void *ctx)
{
	struct rr_server *srv = ctx;
	char again[16];
	uint32_t id = (uint32_t) strtoul(name, NULL, 10);

	/* Only the exact name of a group folder counts. */
	snprintf(again, sizeof(again), "%u", (unsigned) id);

	if (strcmp(again, name) != 0 || !rr_apply_group_deleted(srv->cluster.replay.apply, id)) {
		return RR_OK;
	}

	return delete_group(srv, id);
}

rr_status_t rr_server_group_sweep(struct rr_server *srv)
{
	return rr_dir_list(srv->cfg.global.txlog_dir, visit_log_folder, srv);
}
