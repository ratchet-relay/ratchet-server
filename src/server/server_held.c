/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>

#include "ratchet/core/log.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/server/snapshot_install.h"
#include "ratchet/storage/metafile.h"
#include "ratchet/storage/votefile.h"
#include "server_state_internal.h"

#define HELD_PATH_MAX (RR_PATH_MAX + 32)

static rr_status_t held_path(const struct rr_server *srv, uint32_t id, char *path, size_t cap)
{
	int n = snprintf(path, cap, "%s/%u" RR_SERVER_HELD_SUFFIX, srv->cfg.global.txlog_dir,
	                 (unsigned) id);

	return n < 0 || (size_t) n >= cap ? RR_ERR_INVALID : RR_OK;
}

bool rr_srvheld_present(const struct rr_server *srv, uint32_t id)
{
	char path[HELD_PATH_MAX];
	rr_path_kind_t kind = RR_PATH_OTHER;

	/* A mark that cannot be read counts as present: the copy is then never taken for a new one. */
	return held_path(srv, id, path, sizeof(path)) != RR_OK ||
	       rr_path_kind(path, &kind) != RR_ERR_NOT_FOUND;
}

bool rr_srvheld_lost(const struct rr_server *srv, uint32_t id)
{
	char dir[HELD_PATH_MAX];
	rr_meta_t m;

	if (!rr_srvheld_present(srv, id)) {
		return false;
	}

	int n = snprintf(dir, sizeof(dir), "%s/%u", srv->cfg.global.txlog_dir, (unsigned) id);

	if (n < 0 || (size_t) n >= sizeof(dir)) {
		return false;
	}

	rr_snapshot_install_cfg_t ic = {.group_dir = dir};

	/* An install runs only on a copy that held nothing: its recovery makes it a new copy. */
	if (rr_snapshot_install_pending(&ic)) {
		return false;
	}

	rr_status_t st = rr_meta_load(dir, id, &m);
	bool lost = st == RR_ERR_NOT_FOUND || (st == RR_OK && m.member_count == 0);
	rr_vote_t vote;

	rr_meta_free(&m);
	rr_vote_init(&vote, id);

	/* A saved member list with no good vote file: the vote of this copy is gone with it. */
	if (st == RR_OK && !lost) {
		st = rr_vote_load(dir, &vote);
		lost = st == RR_ERR_NOT_FOUND || st == RR_ERR_CORRUPT;
	}

	return lost;
}

static rr_status_t write_mark(const struct rr_server *srv, uint32_t id)
{
	char path[HELD_PATH_MAX];
	rr_file_t f;
	rr_status_t st = held_path(srv, id, path, sizeof(path));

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

void rr_srvheld_note(rr_server_group_t *g)
{
	if (g->held_mark || g->replay.meta.member_count == 0) {
		return;
	}

	rr_status_t st = write_mark(g->srv, g->id);

	if (st != RR_OK) {
		RR_LOG_WARN("cannot write the held mark of a group, status %d: the next checkpoint tries "
		            "again (group = %u, txlog_dir = %s)",
		            (int) st, (unsigned) g->id, g->srv->cfg.global.txlog_dir);
		return;
	}

	g->held_mark = true;
}

rr_status_t rr_srvheld_remove(const struct rr_server *srv, uint32_t id)
{
	char path[HELD_PATH_MAX];
	rr_status_t st = held_path(srv, id, path, sizeof(path));

	if (st == RR_OK) {
		st = rr_file_unlink(path);
	}

	if (st == RR_OK) {
		st = rr_dir_sync(srv->cfg.global.txlog_dir);
	}

	if (st == RR_ERR_NOT_FOUND) {
		return RR_OK;
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot remove the held mark of a deleted copy, status %d: the next start "
		             "tries again (group = %u, txlog_dir = %s)",
		             (int) st, (unsigned) id, srv->cfg.global.txlog_dir);
	}

	return st;
}
