#include <stdio.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/server/server.h"
#include "ratchet/storage/segment_files.h"
#include "server_state_internal.h"

#define SWEEP_PATH_MAX (RR_PATH_MAX + RR_TOPIC_NAME_MAX + 48)

typedef struct sweep {
	struct rr_server *srv;
	const char *dir;
	const char *part_dir;
	uint32_t keep_id;
	uint32_t hwm;
	uint32_t removed;
	uint32_t dead_id;
} sweep_t;

/* Dead: a topic id that was handed out (at or below the mark), is not live and is not keep_id. */
static bool is_dead(const sweep_t *s, uint32_t id)
{
	rr_topic_def_t def;

	return id != 0 && id <= s->hwm && id != s->keep_id &&
	       rr_apply_topic_def(s->srv->data.replay.apply, id, &def) == RR_ERR_NOT_FOUND;
}

static rr_status_t visit_file(const char *name, void *ctx)
{
	sweep_t *s = ctx;
	char path[SWEEP_PATH_MAX];
	uint64_t base = 0;
	uint32_t id = 0;
	int n;

	char seg_name[RR_SEGMENT_NAME_BYTES];
	size_t len = strlen(name);

	/* An index file is <base>.idx or <base>.sqx: it is as dead as the segment with the same name. */
	if (len >= 4u && len < sizeof(seg_name) &&
	    (strcmp(name + len - 4u, ".idx") == 0 || strcmp(name + len - 4u, ".sqx") == 0)) {
		memcpy(seg_name, name, len + 1u);
		memcpy(seg_name + len - 3u, "prt", 3u);

		if (!rr_segment_file_parse(seg_name, &base)) {
			return RR_OK;
		}
	} else if (!rr_segment_file_parse(name, &base)) {
		return RR_OK;
	}

	n = snprintf(path, sizeof(path), "%s/%s", s->part_dir, name);

	if (n < 0 || (size_t) n >= sizeof(path)) {
		return RR_OK;
	}

	rr_status_t st = rr_segment_peek_topic_id(path, &id);

	if (st != RR_OK) {
		RR_LOG_WARN("a segment file in a topic folder was left alone: its header cannot be read, "
		            "status %d (data_dir = %s)",
		            (int) st, s->srv->cfg.global.data_dir);
		return RR_OK;
	}

	if (!is_dead(s, id)) {
		return RR_OK;
	}

	if (rr_file_unlink(path) != RR_OK) {
		RR_LOG_WARN("a file of a dropped topic could not be removed (topic_id = %u, data_dir = %s)",
		            (unsigned) id, s->srv->cfg.global.data_dir);
		return RR_OK;
	}

	s->removed++;
	s->dead_id = id;
	return RR_OK;
}

/* A partition folder of the topic folder: sweep its files, then drop it when nothing is left. */
static rr_status_t visit_part(const char *name, void *ctx)
{
	sweep_t *s = ctx;
	char path[SWEEP_PATH_MAX];
	rr_path_kind_t kind = RR_PATH_OTHER;
	uint32_t part = 0;
	uint32_t before = s->removed;

	if (!rr_segment_part_parse(name, &part)) {
		return RR_OK;
	}

	int n = snprintf(path, sizeof(path), "%s/%s", s->dir, name);

	if (n < 0 || (size_t) n >= sizeof(path) || rr_path_kind(path, &kind) != RR_OK ||
	    kind != RR_PATH_DIR) {
		return RR_OK;
	}

	s->part_dir = path;

	rr_status_t st = rr_dir_list(path, visit_file, s);

	RR_UNUSED(st);

	if (s->removed > before) {
		st = rr_dir_sync(path);
		RR_UNUSED(st);
		st = rr_dir_remove(path);
		RR_UNUSED(st);
	}

	return RR_OK;
}

rr_status_t rr_server_sweep_folder(struct rr_server *srv, const char *dir, uint32_t keep_id,
                                   uint32_t *removed)
{
	sweep_t s = {.srv = srv,
	             .dir = dir,
	             .keep_id = keep_id,
	             .hwm = rr_apply_topic_id_hwm(srv->data.replay.apply)};
	rr_path_kind_t kind = RR_PATH_OTHER;
	bool folder_gone = false;
	rr_status_t st = rr_path_kind(dir, &kind);

	*removed = 0;

	if (st != RR_OK || kind != RR_PATH_DIR) {
		return RR_OK;
	}

	st = rr_dir_list(dir, visit_part, &s);
	RR_UNUSED(st);

	if (s.removed > 0) {
		rr_status_t sync = rr_dir_sync(dir);

		folder_gone = rr_dir_remove(dir) == RR_OK;

		if (folder_gone) {
			sync = rr_dir_sync(srv->cfg.global.data_dir);
		}

		RR_UNUSED(sync);
		RR_LOG_INFO("removed the files of a dropped topic (topic_id = %u, files = %u, folder "
		            "removed = %d)",
		            (unsigned) s.dead_id, (unsigned) s.removed, folder_gone);
	}

	*removed = s.removed;
	return RR_OK;
}

typedef struct sweep_all {
	struct rr_server *srv;
	uint32_t removed;
} sweep_all_t;

typedef struct leftovers {
	const char *path;
	uint32_t entries;
} leftovers_t;

static rr_status_t count_entry(const char *name, void *ctx)
{
	leftovers_t *l = ctx;
	char path[SWEEP_PATH_MAX];
	rr_path_kind_t kind = RR_PATH_OTHER;
	uint32_t part = 0;
	int n = snprintf(path, sizeof(path), "%s/%s", l->path, name);

	/* An empty partition folder is what a kill during the delete leaves: remove it. */
	if (n > 0 && (size_t) n < sizeof(path) && rr_segment_part_parse(name, &part) &&
	    rr_path_kind(path, &kind) == RR_OK && kind == RR_PATH_DIR && rr_dir_remove(path) == RR_OK) {
		return RR_OK;
	}

	l->entries++;
	return RR_OK;
}

/* A kill between the last file delete and the folder remove leaves an empty folder of no topic. */
static void remove_if_empty(struct rr_server *srv, const char *topic, const char *path)
{
	rr_path_kind_t kind = RR_PATH_OTHER;
	leftovers_t l = {.path = path};
	uint32_t id = 0;

	if (rr_path_kind(path, &kind) != RR_OK || kind != RR_PATH_DIR ||
	    rr_server_topic_find(srv, topic, &id) != RR_ERR_NOT_FOUND ||
	    rr_dir_list(path, count_entry, &l) != RR_OK || l.entries != 0) {
		return;
	}

	if (rr_dir_remove(path) == RR_OK) {
		rr_status_t sync = rr_dir_sync(srv->cfg.global.data_dir);

		RR_UNUSED(sync);
		RR_LOG_INFO("removed the empty folder of a topic that does not exist (data_dir = %s)",
		            srv->cfg.global.data_dir);
	}
}

static rr_status_t visit_folder(const char *name, void *ctx)
{
	sweep_all_t *a = ctx;
	char path[SWEEP_PATH_MAX];
	uint32_t n = 0;
	int len;

	if (!rr_topic_name_valid(name)) {
		return RR_OK;
	}

	len = snprintf(path, sizeof(path), "%s/%s", a->srv->cfg.global.data_dir, name);

	if (len < 0 || (size_t) len >= sizeof(path)) {
		return RR_OK;
	}

	rr_status_t st = rr_server_sweep_folder(a->srv, path, 0, &n);

	RR_UNUSED(st);
	a->removed += n;
	remove_if_empty(a->srv, name, path);
	return RR_OK;
}

uint32_t rr_server_sweep_dead_topics(struct rr_server *srv)
{
	sweep_all_t a = {.srv = srv};
	rr_status_t st = rr_dir_list(srv->cfg.global.data_dir, visit_folder, &a);

	RR_UNUSED(st);
	return a.removed;
}
