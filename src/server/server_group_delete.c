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
