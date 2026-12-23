/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/metafile.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

#define GROUP_PATH_MAX (RR_PATH_MAX + 32)
#define MARKER_SUFFIX ".deleting"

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
static rr_status_t remove_files(const struct rr_server *srv, uint32_t id)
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
		return st;
	}

	RR_LOG_INFO("group deleted (group = %u)", (unsigned) id);
	return rr_srvheld_remove(srv, id);
}

static rr_status_t delete_group(struct rr_server *srv, uint32_t id)
{
	/* A restart must not find the group in the saved table: it would open what is left of it. */
	rr_status_t st = rr_server_cluster_checkpoint(srv);

	if (st != RR_OK) {
		return st;
	}

	rr_server_group_t *g = rr_server_group_find_data(srv, id);

	/* A failed group that waits for its checkpoint: deleted, it needs none. */
	if (g == NULL) {
		for (rr_server_group_t *c = srv->closing; c != NULL; c = c->next) {
			if (c->id == id) {
				rr_server_checkpoint_abandon(c);
				st = rr_server_group_close(c);
				break;
			}
		}
	} else {
		g->deleting = true;

		/* A topic removal changes the store's table from this thread, with no writer to wait on. */
		rr_apply_store_stop(g->replay.apply);
		rr_apply_writers_stop(g->replay.apply);

		/* The extensions hear of each topic: its TOPIC_DETACH entry may never come. */
		while (rr_apply_topic_count(g->replay.apply) > 0) {
			size_t left = rr_apply_topic_count(g->replay.apply);

			rr_apply_topic_remove(g->replay.apply, rr_apply_topic_id_at(g->replay.apply, 0));

			if (rr_apply_topic_count(g->replay.apply) == left) {
				break;
			}
		}

		/* A drop whose folder went aside before the delete: its checkpoint never comes now. */
		rr_srvtomb_saved(g, UINT64_MAX);

		st = rr_server_group_close(g);
	}

	/* What is left is logged and tried again at the next start. */
	if (st == RR_OK && remove_files(srv, id) != RR_OK) {
		return RR_OK;
	}

	return st;
}

static rr_status_t marker_path(const struct rr_server *srv, uint32_t id, char *path, size_t cap)
{
	int n = snprintf(path, cap, "%s/%u" MARKER_SUFFIX, srv->cfg.global.txlog_dir, (unsigned) id);

	return n < 0 || (size_t) n >= cap ? RR_ERR_INVALID : RR_OK;
}

/* Durable before the copy is touched: a start finishes a marked delete without reading its files.
 */
static rr_status_t write_marker(const struct rr_server *srv, uint32_t id)
{
	char path[GROUP_PATH_MAX];
	rr_file_t f;
	rr_status_t st = marker_path(srv, id, path, sizeof(path));

	if (st == RR_OK) {
		st = rr_file_open(path, RR_FILE_WRITE | RR_FILE_CREATE, &f);
	}

	if (st != RR_OK) {
		return st;
	}

	st = rr_file_sync(&f);
	rr_file_close(&f);
	return st == RR_OK ? rr_dir_sync(srv->cfg.global.txlog_dir) : st;
}

/* Delete a copy that its row does not list. The marker goes once every file of it is gone. */
static rr_status_t delete_marked(struct rr_server *srv, uint32_t id)
{
	char dir[GROUP_PATH_MAX];
	char marker[GROUP_PATH_MAX];
	rr_path_kind_t kind = RR_PATH_OTHER;
	rr_status_t st = marker_path(srv, id, marker, sizeof(marker));

	snprintf(dir, sizeof(dir), "%s/%u", srv->cfg.global.txlog_dir, (unsigned) id);

	if (st == RR_OK) {
		st = write_marker(srv, id);
	}

	if (st == RR_OK) {
		st = delete_group(srv, id);
	}

	/* A folder or a held mark that is left is logged and tried again at the next start. */
	if (st != RR_OK || rr_path_kind(dir, &kind) != RR_ERR_NOT_FOUND ||
	    rr_srvheld_present(srv, id)) {
		return st;
	}

	st = rr_file_unlink(marker);

	if (st == RR_OK) {
		st = rr_dir_sync(srv->cfg.global.txlog_dir);
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot remove the delete marker of a group, status %d: the next start tries "
		             "again (group = %u, txlog_dir = %s)",
		             (int) st, (unsigned) id, srv->cfg.global.txlog_dir);
	}

	return RR_OK;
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

	/* A failed group that waits for its checkpoint is closed by the delete. */
	g = srv->closing;

	while (g != NULL && st == RR_OK) {
		rr_server_group_t *next = g->next;

		if (rr_apply_group_deleted(srv->cluster.replay.apply, g->id)) {
			st = delete_group(srv, g->id);
		}

		g = next;
	}

	return st;
}

/* Scans only the entries added since the last call, unless the applied index moved. */
static rr_status_t votes_by_log(rr_server_group_t *g, bool *votes)
{
	uint64_t from = rr_consensus_applied_index(g->consensus) + 1;
	uint64_t next = 0;
	int vote = -1;

	if (g->tail_from != from || g->tail_next < from) {
		g->tail_from = from;
		g->tail_next = from;
		g->tail_votes = false;
	}

	rr_status_t st = rr_consensus_member_log_vote(g->consensus, g->tail_next, &next, &vote);

	if (st != RR_OK) {
		g->tail_from = 0;
		return st;
	}

	g->tail_next = next;
	g->tail_votes = vote < 0 ? g->tail_votes : vote == 1;
	*votes = g->tail_votes;
	return RR_OK;
}

/*
 * A removed node never applies its own removal or the CONFIG entries that the leader committed
 * after it last heard the commit index, so its Raft view can lag its own log for good.
 */
static bool votes_here(rr_server_group_t *g, rr_status_t *st)
{
	rr_consensus_member_t m[RR_CONSENSUS_MEMBERS_MAX];
	int32_t self = (int32_t) g->srv->cfg.global.node_id;
	bool by_log = false;

	*st = RR_OK;

	if (rr_consensus_is_leader(g->consensus)) {
		return true;
	}

	size_t n = rr_consensus_members(g->consensus, m, RR_CONSENSUS_MEMBERS_MAX);

	n = n > RR_CONSENSUS_MEMBERS_MAX ? RR_CONSENSUS_MEMBERS_MAX : n;

	for (size_t i = 0; i < n; i++) {
		if (m[i].id == self && m[i].voting != 0) {
			return true;
		}
	}

	*st = votes_by_log(g, &by_log);
	return *st != RR_OK || by_log;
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
		rr_status_t read = RR_OK;
		bool keep = false;

#ifdef RR_TEST_HOOKS
		keep = g->id == atomic_load(&srv->test_hold);
#endif

		if (rr_srvmember_listed(srv, g->id, srv->cfg.global.node_id)) {
			g->unlist_warned = false;
		} else if (keep) {
			held = true;
		} else if (votes_here(g, &read)) {
			if (!g->unlist_warned && read != RR_OK) {
				RR_LOG_WARN("the row no longer lists this node, but its log cannot be read, status "
				            "%d: the copy is kept (group = %u)",
				            (int) read, (unsigned) g->id);
			} else if (!g->unlist_warned) {
				RR_LOG_WARN("the row no longer lists this node, but it is a voter or the leader "
				            "of the group: the copy is kept (group = %u)",
				            (unsigned) g->id);
			}

			g->unlist_warned = true;
			held = true;
		} else {
			RR_LOG_INFO("the row no longer lists this node: its copy is deleted (group = %u)",
			            (unsigned) g->id);
			st = delete_marked(srv, g->id);
		}

		g = next;
	}

	if (st == RR_OK) {
		srv->unlist_seen = applied;
		srv->unlist_held = held;
	}

	return st;
}

/* The group id of a log folder name, or of a delete marker name with suffix. 0 for neither. */
static uint32_t id_of(const char *name, const char *suffix)
{
	char again[16 + sizeof(MARKER_SUFFIX)];
	uint32_t id = (uint32_t) strtoul(name, NULL, 10);

	snprintf(again, sizeof(again), "%u%s", (unsigned) id, suffix);
	return strcmp(again, name) == 0 ? id : 0;
}

bool rr_server_group_has_copy(const struct rr_server *srv, uint32_t id)
{
	char dir[GROUP_PATH_MAX];
	char marker[GROUP_PATH_MAX];
	rr_path_kind_t kind = RR_PATH_OTHER;

	if (marker_path(srv, id, marker, sizeof(marker)) != RR_OK ||
	    rr_path_kind(marker, &kind) != RR_ERR_NOT_FOUND) {
		return false;
	}

	snprintf(dir, sizeof(dir), "%s/%u", srv->cfg.global.txlog_dir, (unsigned) id);
	return rr_path_kind(dir, &kind) == RR_OK;
}

typedef struct {
	const struct rr_server *srv;
	uint32_t any;
	uint32_t listed;
} first_copy_t;

static void take_lowest(uint32_t *at, uint32_t id)
{
	if (*at == 0 || id < *at) {
		*at = id;
	}
}

/* A data group copy: its held mark, or a log folder with a saved member list. */
static rr_status_t visit_copy(const char *name, void *ctx)
{
	first_copy_t *fc = ctx;
	char dir[GROUP_PATH_MAX];
	uint32_t id = id_of(name, RR_SERVER_HELD_SUFFIX);

	if (id != 0) {
		take_lowest(&fc->any, id);
		return RR_OK;
	}

	id = id_of(name, "");

	if (id == 0 || !rr_server_group_has_copy(fc->srv, id)) {
		return RR_OK;
	}

	rr_meta_t m;

	snprintf(dir, sizeof(dir), "%s/%u", fc->srv->cfg.global.txlog_dir, (unsigned) id);

	if (rr_meta_load(dir, id, &m) == RR_OK && m.member_count > 0) {
		take_lowest(&fc->any, id);
		take_lowest(&fc->listed, id);
	}

	rr_meta_free(&m);
	return RR_OK;
}

rr_status_t rr_server_group_first_copy(const struct rr_server *srv, uint32_t *any, uint32_t *listed)
{
	first_copy_t fc = {.srv = srv, .any = 0, .listed = 0};
	rr_status_t st = rr_dir_list(srv->cfg.global.txlog_dir, visit_copy, &fc);

	*any = fc.any;
	*listed = fc.listed;
	return st == RR_ERR_NOT_FOUND ? RR_OK : st;
}

static rr_status_t visit_log_folder(const char *name, void *ctx)
{
	struct rr_server *srv = ctx;
	uint32_t id = id_of(name, MARKER_SUFFIX);

	if (id != 0) {
		RR_LOG_INFO("a delete that was cut short is finished (group = %u)", (unsigned) id);
		return delete_marked(srv, id);
	}

	id = id_of(name, RR_SERVER_HELD_SUFFIX);

	if (id != 0) {
		rr_status_t st = RR_OK;

		if (rr_apply_group_deleted(srv->cluster.replay.apply, id)) {
			st = rr_srvheld_remove(srv, id);
		}

		return st == RR_OK || st == RR_ERR_IO ? RR_OK : st;
	}

	id = id_of(name, "");

	if (id == 0) {
		return RR_OK;
	}

	return rr_apply_group_deleted(srv->cluster.replay.apply, id) ? delete_group(srv, id) : RR_OK;
}

rr_status_t rr_server_group_sweep(struct rr_server *srv)
{
	return rr_dir_list(srv->cfg.global.txlog_dir, visit_log_folder, srv);
}
