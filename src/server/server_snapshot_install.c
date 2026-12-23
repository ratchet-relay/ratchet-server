/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/server/snapshot_install.h"
#include "ratchet/storage/txlog.h"
#include "server_snapshot_internal.h"

#define PATH_BYTES 1024u
#define MARKER "installing"
#define META_FILE "meta.mta"
#define VOTE_FILE "vote.mta" /* the term and vote of this node: never part of a snapshot */
#define STAGING_META_TMP "meta.mta.tmp"
#define COPY_BYTES (64u * 1024u)

static rr_status_t join(char *out, const char *a, const char *b)
{
	int n = snprintf(out, PATH_BYTES, "%s/%s", a, b);

	return n < 0 || (size_t) n >= PATH_BYTES ? RR_ERR_INVALID : RR_OK;
}

typedef struct sweep {
	const char *dir;
	bool keep_own; /* the marker and the vote file stay */
	bool dirs_only;
} sweep_t;

static rr_status_t sweep_entry(const char *name, void *ctx)
{
	const sweep_t *s = ctx;
	char path[PATH_BYTES];
	rr_path_kind_t kind = RR_PATH_OTHER;

	if ((s->keep_own && (strcmp(name, MARKER) == 0 || strcmp(name, VOTE_FILE) == 0)) ||
	    join(path, s->dir, name) != RR_OK) {
		return RR_OK;
	}

	if (s->dirs_only && (rr_path_kind(path, &kind) != RR_OK || kind != RR_PATH_DIR)) {
		return RR_OK;
	}

	rr_srvsnap_remove_tree(path);

	return RR_OK;
}

/* Delete what dir holds. A missing dir is fine. */
static void sweep_dir(const char *dir, bool keep_own, bool dirs_only)
{
	sweep_t s = {.dir = dir, .keep_own = keep_own, .dirs_only = dirs_only};

	(void) rr_dir_list(dir, sweep_entry, &s);
}

static rr_status_t marker_path(const rr_snapshot_install_cfg_t *cfg, char *out)
{
	return join(out, cfg->group_dir, MARKER);
}

bool rr_snapshot_install_pending(const rr_snapshot_install_cfg_t *cfg)
{
	char path[PATH_BYTES];
	rr_path_kind_t kind = RR_PATH_OTHER;

	return marker_path(cfg, path) == RR_OK && rr_path_kind(path, &kind) == RR_OK;
}

static rr_status_t write_marker(const char *path)
{
	rr_file_t f;
	rr_status_t st = rr_file_open(path, RR_FILE_WRITE | RR_FILE_CREATE, &f);

	if (st != RR_OK) {
		return st;
	}

	st = rr_file_pwrite(&f, "1", 1, 0);

	if (st == RR_OK) {
		st = rr_file_sync(&f);
	}

	rr_file_close(&f);

	return st;
}

/* Copy src to dst through a temporary name, so that dst is whole or absent. */
static rr_status_t copy_file(const char *src, const char *dst_dir, const char *name)
{
	char tmp[PATH_BYTES];
	char dst[PATH_BYTES];
	uint8_t buf[COPY_BYTES];
	rr_file_t in;
	rr_file_t out;
	uint64_t off = 0;
	rr_status_t st = join(tmp, dst_dir, STAGING_META_TMP);

	if (st == RR_OK) {
		st = join(dst, dst_dir, name);
	}

	if (st != RR_OK) {
		return st;
	}

	st = rr_file_open(src, RR_FILE_READ, &in);

	if (st != RR_OK) {
		return st == RR_ERR_NOT_FOUND ? RR_ERR_CORRUPT : st;
	}

	st = rr_file_open(tmp, RR_FILE_WRITE | RR_FILE_CREATE, &out);

	if (st != RR_OK) {
		rr_file_close(&in);

		return st;
	}

	(void) rr_file_truncate(&out, 0);

	for (;;) {
		size_t got = 0;

		st = rr_file_pread(&in, buf, sizeof(buf), off, &got);

		if (st != RR_OK || got == 0) {
			break;
		}

		st = rr_file_pwrite(&out, buf, got, off);

		if (st != RR_OK) {
			break;
		}

		off += got;
	}

	if (st == RR_OK) {
		st = rr_file_sync(&out);
	}

	rr_file_close(&in);
	rr_file_close(&out);

	return st == RR_OK ? rr_file_rename(tmp, dst) : st;
}

typedef struct move {
	const char *from;
	const char *to;
	rr_status_t st;
} move_t;

/* Move each entry of from into to. An entry that exists in to is replaced. */
static rr_status_t move_entry(const char *name, void *ctx)
{
	move_t *m = ctx;
	char src[PATH_BYTES];
	char dst[PATH_BYTES];

	if (join(src, m->from, name) != RR_OK || join(dst, m->to, name) != RR_OK) {
		m->st = RR_ERR_INVALID;

		return m->st;
	}

	rr_srvsnap_remove_tree(dst);
	m->st = rr_file_rename(src, dst);

	if (m->st != RR_OK) {
		RR_LOG_ERROR("snapshot install: cannot move a folder, status %d (from = %s, to = %s)",
		             (int) m->st, src, dst);
	}

	return m->st;
}

static rr_status_t move_all(const char *from, const char *to)
{
	move_t m = {.from = from, .to = to, .st = RR_OK};
	rr_path_kind_t kind = RR_PATH_OTHER;

	if (rr_path_kind(from, &kind) != RR_OK) {
		return RR_OK; /* nothing was staged */
	}

	rr_status_t st = rr_dir_create_all(to);

	if (st == RR_OK) {
		st = rr_dir_list(from, move_entry, &m);
	}

	return st != RR_OK ? st : m.st;
}

rr_status_t rr_snapshot_install(const rr_snapshot_install_cfg_t *cfg, uint64_t index, uint64_t term)
{
	char marker[PATH_BYTES];
	char meta[PATH_BYTES];
	char topics[PATH_BYTES];
	char ext_from[PATH_BYTES];
	char ext_to[PATH_BYTES];
	char staging[PATH_BYTES];
	bool has_topics = cfg->data_dir != NULL && cfg->topics_staging != NULL;
	rr_path_kind_t kind = RR_PATH_OTHER;
	rr_status_t st = marker_path(cfg, marker);

	if (st == RR_OK) {
		st = join(meta, cfg->staging, META_FILE);
	}

	if (st == RR_OK && has_topics &&
	    snprintf(topics, sizeof(topics), "%s", cfg->topics_staging) >= (int) sizeof(topics)) {
		st = RR_ERR_INVALID;
	}

	if (st == RR_OK) {
		st = join(ext_from, cfg->staging, "extensions");
	}

	if (st == RR_OK && cfg->data_dir != NULL) {
		st = join(ext_to, cfg->datadir, "extensions");
	}

	if (st == RR_OK &&
	    snprintf(staging, sizeof(staging), "%s", cfg->staging) >= (int) sizeof(staging)) {
		st = RR_ERR_INVALID;
	}

	if (st != RR_OK) {
		return st;
	}

	if (rr_path_kind(meta, &kind) != RR_OK || kind != RR_PATH_FILE) {
		RR_LOG_ERROR("snapshot install: the staging folder has no meta.mta (staging = %s)",
		             cfg->staging);

		return RR_ERR_CORRUPT;
	}

	if (has_topics && (rr_path_kind(topics, &kind) != RR_OK || kind != RR_PATH_DIR)) {
		RR_LOG_ERROR("snapshot install: the folder of the staged topics is missing "
		             "(topics_staging = %s)",
		             topics);

		return RR_ERR_CORRUPT;
	}

	st = rr_dir_create_all(cfg->group_dir);

	if (st == RR_OK) {
		st = write_marker(marker);
	}

	if (st == RR_OK) {
		st = rr_dir_sync(cfg->group_dir);
	}

	if (st != RR_OK) {
		return st;
	}

	sweep_dir(cfg->group_dir, true, false);

	st = copy_file(meta, cfg->group_dir, META_FILE);

	if (st == RR_OK) {
		rr_txlog_config_t lcfg = {0};

		lcfg.dir = cfg->group_dir;
		lcfg.group_id = cfg->group_id;
		lcfg.file_bytes = cfg->file_bytes;
		lcfg.kek = cfg->kek;
		st = rr_txlog_install(&lcfg, index, term);
	}

	/* A snapshot with no topics has no folder to move, and the sync below needs data_dir. */
	if (st == RR_OK && cfg->data_dir != NULL) {
		st = rr_dir_create_all(cfg->data_dir);
	}

	if (st == RR_OK && has_topics) {
		st = move_all(topics, cfg->data_dir);
	}

	if (st == RR_OK && cfg->data_dir != NULL) {
		st = move_all(ext_from, ext_to);
	}

	if (st == RR_OK) {
		st = rr_dir_sync(cfg->group_dir);
	}

	if (st == RR_OK && cfg->data_dir != NULL) {
		st = rr_dir_sync(cfg->data_dir);
	}

	if (st == RR_OK && cfg->data_dir != NULL && rr_path_kind(ext_to, &kind) == RR_OK) {
		st = rr_dir_sync(ext_to);
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("snapshot install failed, status %d (group_dir = %s, data_dir = %s)", (int) st,
		             cfg->group_dir, cfg->data_dir != NULL ? cfg->data_dir : "none");

		return st;
	}

	if (has_topics) {
		rr_srvsnap_remove_tree(topics);
	}

	rr_srvsnap_remove_tree(staging);
	(void) rr_file_unlink(marker);

	return rr_dir_sync(cfg->group_dir);
}

rr_status_t rr_snapshot_install_recover(const rr_snapshot_install_cfg_t *cfg, bool *wiped)
{
	char ext[PATH_BYTES];
	char staging[PATH_BYTES];
	char topics[PATH_BYTES];
	char marker[PATH_BYTES];
	bool has_topics = cfg->data_dir != NULL && cfg->topics_staging != NULL;

	*wiped = false;

	if (!rr_snapshot_install_pending(cfg)) {
		return RR_OK;
	}

	if ((cfg->data_dir != NULL && join(ext, cfg->datadir, "extensions") != RR_OK) ||
	    marker_path(cfg, marker) != RR_OK ||
	    snprintf(staging, sizeof(staging), "%s", cfg->staging) >= (int) sizeof(staging) ||
	    (has_topics &&
	     snprintf(topics, sizeof(topics), "%s", cfg->topics_staging) >= (int) sizeof(topics))) {
		return RR_ERR_INVALID;
	}

	RR_LOG_WARN("a snapshot install was cut short: the group is wiped and joins again "
	            "(group_dir = %s, data_dir = %s)",
	            cfg->group_dir, cfg->data_dir != NULL ? cfg->data_dir : "none");

	if (cfg->data_dir != NULL) {
		sweep_dir(cfg->data_dir, false, true);
		rr_srvsnap_remove_tree(ext);
	}

	if (has_topics) {
		rr_srvsnap_remove_tree(topics);
	}

	rr_srvsnap_remove_tree(staging);
	sweep_dir(cfg->group_dir, true, false);
	(void) rr_dir_sync(cfg->group_dir);
	(void) rr_file_unlink(marker);
	*wiped = true;

	return rr_dir_sync(cfg->group_dir);
}
