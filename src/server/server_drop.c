/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/format/drop_payload.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/server/server.h"
#include "ratchet/storage/extblob.h"
#include "server_client_internal.h"
#include "server_clock_internal.h"
#include "server_state_internal.h"

#define TOPIC_PATH_MAX (RR_PATH_MAX + RR_TOPIC_NAME_MAX + 48)

/* A held or skipped attach: after this long not electable, then an ERROR and a retry each time. */
#define ATTACH_HOLD_WARN_US 1000000u

bool rr_server_topic_dropping(const rr_server_group_t *g, uint32_t topic_id)
{
	return g->drop_topic_id == topic_id && g->drop_index > rr_consensus_applied_index(g->consensus);
}

bool rr_srvtopic_drop_pending(const struct rr_server *srv, uint32_t topic_id)
{
	return srv->topic_drop_id == topic_id &&
	       srv->topic_drop_index > rr_consensus_applied_index(srv->cluster.consensus);
}

bool rr_srvtopic_table_ready(const struct rr_server *srv)
{
	const rr_consensus_t *c = srv->cluster.consensus;

	return rr_consensus_applied_term(c) == rr_consensus_term(c);
}

typedef struct purge {
	const char *dir;
	uint32_t files;
	uint64_t bytes;
	bool count_bytes;
#ifdef RR_TEST_HOOKS
	uint32_t limit; /* rr_server_test_drop_halt 4: files deleted before it stops, 0 for all */
#endif
} purge_t;

/* Visit every file under a topic folder: the files of the partition folders and any stray file. */
typedef rr_status_t (*tree_fn)(purge_t *p, const char *path);

typedef struct tree {
	purge_t *p;
	tree_fn fn;
	const char *dir;
	bool remove_dirs;
} tree_t;

static rr_status_t tree_visit(const char *name, void *ctx)
{
	tree_t *t = ctx;
	char path[TOPIC_PATH_MAX];
	rr_path_kind_t kind = RR_PATH_OTHER;
	int n = snprintf(path, sizeof(path), "%s/%s", t->dir, name);

	if (n < 0 || (size_t) n >= sizeof(path)) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_path_kind(path, &kind);

	if (st != RR_OK) {
		return st == RR_ERR_NOT_FOUND ? RR_OK : st;
	}

	if (kind != RR_PATH_DIR) {
		return t->fn(t->p, path);
	}

	tree_t sub = *t;

	sub.dir = path;
	st = rr_dir_list(path, tree_visit, &sub);

	if (st == RR_OK && t->remove_dirs) {
		st = rr_dir_remove(path);
	}

	return st == RR_ERR_NOT_FOUND ? RR_OK : st;
}

static rr_status_t walk_tree(purge_t *p, const char *dir, tree_fn fn, bool remove_dirs)
{
	tree_t t = {.p = p, .fn = fn, .dir = dir, .remove_dirs = remove_dirs};

	return rr_dir_list(dir, tree_visit, &t);
}

static rr_status_t purge_file(purge_t *p, const char *path)
{
#ifdef RR_TEST_HOOKS
	if (p->limit != 0 && p->files >= p->limit) {
		return RR_ERR_TIMEOUT;
	}
#endif

	uint64_t bytes = p->count_bytes ? rr_server_file_bytes(path) : 0;
	rr_status_t st = rr_file_unlink(path);

	if (st == RR_OK) {
		p->files++;
		p->bytes += bytes;
	}

	return st == RR_ERR_NOT_FOUND ? RR_OK : st;
}

static rr_status_t size_file(purge_t *p, const char *path)
{
	p->files++;
	p->bytes += rr_server_file_bytes(path);
	return RR_OK;
}

/* Close the segments of the topic and take them out of the list that the server closes. */
static void close_writers(rr_server_group_t *g, uint32_t topic_id)
{
	size_t keep = 0;

	for (size_t i = 0; i < g->seg_count; i++) {
		if (rr_segment_topic_id(g->segs[i]) == topic_id) {
			rr_segment_close(g->segs[i]);
		} else {
			g->segs[keep++] = g->segs[i];
		}
	}

	g->seg_count = keep;
}

/* Delete the folder dir and all it holds; a folder that is not there is not an error. */
static rr_status_t remove_folder(const rr_server_group_t *g, const char *dir, purge_t *p)
{
	p->dir = dir;

	rr_status_t st = walk_tree(p, dir, purge_file, true);

	if (st == RR_OK) {
		st = rr_dir_remove(dir);
	}

	if (st == RR_ERR_NOT_FOUND) {
		return RR_OK;
	}

	if (st == RR_OK) {
		st = rr_dir_sync(g->topics_dir);
	}

	return st;
}

rr_status_t rr_srvtomb_path(const rr_server_group_t *g, uint32_t topic_id, char *out, size_t cap)
{
	int n = snprintf(out, cap, "%s/" RR_SRVTOMB_PREFIX "%u", g->topics_dir, (unsigned) topic_id);

	return n < 0 || (size_t) n >= cap ? RR_ERR_INVALID : RR_OK;
}

rr_status_t rr_srvtomb_topic_dir(const rr_server_group_t *g, const char *name, size_t len,
                                 char *out, size_t cap)
{
	for (size_t i = 0; i < g->tomb_count; i++) {
		const rr_srvtomb_t *t = &g->tombs[i];

		if (t->moved && strlen(t->name) == len && memcmp(t->name, name, len) == 0) {
			return rr_srvtomb_path(g, t->topic_id, out, cap);
		}
	}

	int n = snprintf(out, cap, "%s/%.*s", g->topics_dir, (int) len, name);

	return n < 0 || (size_t) n >= cap ? RR_ERR_INVALID : RR_OK;
}

rr_status_t rr_server_drop_topic(void *ctx, const rr_topic_def_t *def, uint64_t index)
{
	rr_server_group_t *g = ctx;
	struct rr_server *srv = g->srv;
	size_t ended = rr_srvsub_drop_topic(srv, def->topic_id);
	size_t rolled = rr_srvtxn_abort_topic(srv, def->topic_id);

	/* The local tables must forget the topic too: the checkpoint saves the local cursors. */
	rr_cursor_table_t *local[] = {g->cur_local, g->cur_pending, g->sub_hw};

	for (size_t i = 0; i < sizeof(local) / sizeof(local[0]); i++) {
		if (local[i] != NULL) {
			rr_cursor_table_drop_topic(local[i], def->topic_id);
		}
	}

	RR_LOG_DEBUG("a dropped topic ended %zu subscriptions and rolled back %zu transactions "
	             "(topic_id = %u)",
	             ended, rolled, (unsigned) def->topic_id);

	if (g->tomb_count == g->tomb_cap) {
		size_t cap = g->tomb_cap == 0 ? 2u : g->tomb_cap * 2;
		rr_srvtomb_t *grown = rr_realloc(RR_MEM_MISC, g->tombs, cap * sizeof(*grown));

		if (grown == NULL) {
			RR_LOG_ERROR("no memory for the tombstone of a dropped topic: its folder stays until "
			             "the next start (topic_id = %u)",
			             (unsigned) def->topic_id);
			return RR_ERR_NOMEM;
		}

		g->tombs = grown;
		g->tomb_cap = cap;
	}

	rr_srvtomb_t *t = &g->tombs[g->tomb_count++];

	memset(t, 0, sizeof(*t));
	t->index = index;
	t->topic_id = def->topic_id;
	t->partitions = def->partition_count;
	t->ext_mask = rr_apply_ext_mask(def);
	memcpy(t->name, def->name, sizeof(t->name));
	return RR_OK;
}

/* Rename the folder of the dropped topic named name to its tombstone folder, then sync the parent.
 */
static rr_status_t move_aside(const rr_server_group_t *g, const char *name, uint32_t topic_id)
{
	char dir[TOPIC_PATH_MAX];
	char tomb[TOPIC_PATH_MAX];
	rr_status_t st = rr_server_topic_dir(g, name, dir, sizeof(dir));

	if (st == RR_OK) {
		st = rr_srvtomb_path(g, topic_id, tomb, sizeof(tomb));
	}

	if (st != RR_OK) {
		return st;
	}

	rr_path_kind_t kind = RR_PATH_OTHER;

	st = rr_path_kind(dir, &kind);

	if (st == RR_OK) {
		st = rr_file_rename(dir, tomb);

		if (st == RR_OK) {
			st = rr_dir_sync(g->topics_dir);
		}
	} else if (st == RR_ERR_NOT_FOUND) {
		st = RR_OK;
	}

	return st;
}

rr_status_t rr_server_drop_files(void *ctx, const rr_topic_def_t *def, uint64_t index)
{
	rr_server_group_t *g = ctx;
	uint32_t halt = 0;
	size_t ti = 0;

#ifdef RR_TEST_HOOKS
	halt = atomic_load(&g->srv->test_drop_halt);
#endif
	close_writers(g, def->topic_id);

	while (ti < g->tomb_count && g->tombs[ti].topic_id != def->topic_id) {
		ti++;
	}

	if (halt == 1) {
		return RR_OK;
	}

	rr_status_t st = move_aside(g, def->name, def->topic_id);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot move the folder of a dropped topic aside, status %d: it is tried "
		             "again each second while a new topic of that name waits, and at the next "
		             "start (topic_id = %u, dropped at log index %llu, data_dir = %s)",
		             (int) st, (unsigned) def->topic_id, (unsigned long long) index,
		             g->srv->cfg.global.data_dir);

		if (ti < g->tomb_count) {
			g->tombs[ti].move_failed = true;
		}

		return st;
	}

	if (ti < g->tomb_count) {
		g->tombs[ti].moved = true;
		g->tombs[ti].move_failed = false;
	}

	/* A deleted group: no checkpoint names the topic any more, so its files go now. */
	if (g->deleting) {
		rr_srvtomb_saved(g, UINT64_MAX);
	} else {
		g->ckpt_now = halt != 2;
	}

	return RR_OK;
}

void rr_srvtomb_saved(rr_server_group_t *g, uint64_t saved_index)
{
	uint32_t halt = 0;
	size_t i = 0;

#ifdef RR_TEST_HOOKS
	halt = atomic_load(&g->srv->test_drop_halt);
#endif

	if (halt != 0 && halt != 4) {
		return;
	}

	while (i < g->tomb_count) {
		const rr_srvtomb_t *t = &g->tombs[i];
		char tomb[TOPIC_PATH_MAX];

		if (!t->moved || t->index > saved_index ||
		    rr_srvtomb_path(g, t->topic_id, tomb, sizeof(tomb)) != RR_OK) {
			i++;
			continue;
		}

		rr_ext_drop_event_t ev = {0};
		purge_t purge = {0};

		ev.size = (uint32_t) sizeof(ev);
		ev.topic_id = t->topic_id;
		ev.partitions = t->partitions;
		ev.start_us = rr_hooks_active() ? rr_hooks_now_us() : 0;
		ev.group_id = g->id;
		ev.group_role = ev.start_us != 0 ? rr_srvext_role(g) : 0u;
		purge.count_bytes = ev.start_us != 0;

#ifdef RR_TEST_HOOKS
		if (halt == 4) {
			purge_t all = {0};

			if (walk_tree(&all, tomb, size_file, false) == RR_OK) {
				purge.limit = all.files / 2u + 1u;
			}
		}
#endif

		rr_status_t st = remove_folder(g, tomb, &purge);

		if (halt == 4) {
			return;
		}

		if (st != RR_OK) {
			RR_LOG_ERROR("cannot delete the files of a dropped topic, status %d: the next "
			             "checkpoint tries again (topic_id = %u, data_dir = %s)",
			             (int) st, (unsigned) t->topic_id, g->srv->cfg.global.data_dir);
			i++;
			continue;
		}

		st = rr_extblob_remove_topic(g->files_dir, t->topic_id);

		if (st != RR_OK) {
			RR_LOG_WARN("cannot delete the extension blobs of a dropped topic, status %d "
			            "(topic_id = %u)",
			            (int) st, (unsigned) t->topic_id);
		}

		RR_LOG_INFO("topic files removed (topic_id = %u, dropped at log index %llu, files = %u)",
		            (unsigned) t->topic_id, (unsigned long long) t->index, (unsigned) purge.files);

		if (ev.start_us != 0) {
			ev.files = purge.files;
			ev.bytes = purge.bytes;
			rr_hooks_after_drop(&ev, 0, t->ext_mask);
		}

		memmove(&g->tombs[i], &g->tombs[i + 1], (g->tomb_count - i - 1) * sizeof(*g->tombs));
		g->tomb_count--;
	}
}

bool rr_srvtomb_blocks(const rr_server_group_t *g, const char *name)
{
	for (size_t i = 0; i < g->tomb_count; i++) {
		if (strcmp(g->tombs[i].name, name) == 0) {
			return true;
		}
	}

	return false;
}

void rr_srvtomb_release(rr_server_group_t *g)
{
	rr_srvtomb_saved(g, g->replay.meta.applied_index);
}

static const rr_srvtomb_t *tomb_of(const rr_server_group_t *g, uint32_t topic_id)
{
	for (size_t i = 0; i < g->tomb_count; i++) {
		if (g->tombs[i].topic_id == topic_id) {
			return &g->tombs[i];
		}
	}

	return NULL;
}

static void retry_moves(rr_server_group_t *g)
{
	for (size_t i = 0; i < g->tomb_count; i++) {
		rr_srvtomb_t *t = &g->tombs[i];

		if (!t->move_failed) {
			continue;
		}

		rr_status_t st = move_aside(g, t->name, t->topic_id);

		if (st != RR_OK) {
			RR_LOG_ERROR("cannot move the folder of a dropped topic aside, status %d: it is tried "
			             "again each second while a new topic of that name waits, and at the next "
			             "start (topic_id = %u, dropped at log index %llu, data_dir = %s)",
			             (int) st, (unsigned) t->topic_id, (unsigned long long) t->index,
			             g->srv->cfg.global.data_dir);
			continue;
		}

		t->moved = true;
		t->move_failed = false;
		g->ckpt_now = true;
		RR_LOG_INFO("the folder of a dropped topic is moved aside after a retry (topic_id = %u, "
		            "group = %u)",
		            (unsigned) t->topic_id, (unsigned) g->id);
	}
}

static void hold_error(rr_server_group_t *g, uint64_t now)
{
	const struct rr_server *srv = g->srv;
	const rr_srvtomb_t *t = tomb_of(g, g->attach_hold_tomb);
	char note[128];

	note[0] = '\0';

	if (rr_consensus_is_leader(g->consensus)) {
		int32_t to = rr_srvfull_hand_off(g);

		if (to >= 0) {
			snprintf(note, sizeof(note), "; it hands the group to node %d", (int) to);
		} else {
			snprintf(note, sizeof(note),
			         "; it leads the group and no other voter is healthy and caught up to "
			         "take over, so writes wait");
		}
	}

	if (t == NULL) {
		return;
	}

	RR_LOG_ERROR("a new topic has waited %llu s %s, so group %s applies no entry on this node%s "
	             "(group id = %u, topic = %s, dropped topic_id = %u, data_dir = %s)",
	             (unsigned long long) ((now - g->attach_hold_since_us) / 1000000u),
	             t->move_failed ? "because the folder of its dropped namesake cannot be moved aside"
	                            : "for the files of its dropped namesake to be deleted",
	             rr_server_group_name(srv, g->id), note, (unsigned) g->id, t->name,
	             (unsigned) t->topic_id, srv->cfg.global.data_dir);
}

static void skip_error(const rr_server_group_t *g, uint64_t now)
{
	const struct rr_server *srv = g->srv;
	const rr_srvtomb_t *t = tomb_of(g, g->attach_skip_tomb);

	if (t == NULL) {
		return;
	}

	RR_LOG_ERROR("a new topic has waited %llu s %s, so it is not attached yet (group id = %u, "
	             "topic = %s, dropped topic_id = %u, data_dir = %s)",
	             (unsigned long long) ((now - g->attach_skip_since_us) / 1000000u),
	             t->move_failed ? "because the folder of its dropped namesake cannot be moved aside"
	                            : "for the files of its dropped namesake to be deleted",
	             (unsigned) g->id, t->name, (unsigned) t->topic_id, srv->cfg.global.data_dir);
}

void rr_srvtomb_hold_tick(rr_server_group_t *g)
{
	uint64_t now = 0;

	if ((!g->attach_hold && !g->attach_skip) || rr_srvclock_us(&now) != RR_OK) {
		return;
	}

	if (g->attach_skip && !rr_consensus_is_leader(g->consensus)) {
		g->attach_skip = false;
		g->attach_skip_since_us = 0;
		g->attach_skip_warn_us = 0;
		g->attach_skip_tomb = 0;
	}

	if (g->attach_hold && !g->attach_stuck &&
	    now - g->attach_hold_since_us >= ATTACH_HOLD_WARN_US) {
		g->attach_stuck = true;
		rr_server_ext_sync(g);
	}

	bool hold_due = g->attach_hold && now - g->attach_hold_warn_us >= ATTACH_HOLD_WARN_US;
	bool skip_due = g->attach_skip && now - g->attach_skip_warn_us >= ATTACH_HOLD_WARN_US;

	if (!hold_due && !skip_due) {
		return;
	}

	retry_moves(g);
	g->ckpt_now = true;

	if (hold_due) {
		g->attach_hold_warn_us = now;
		hold_error(g, now);
	}

	if (skip_due) {
		g->attach_skip_warn_us = now;
		skip_error(g, now);
	}
}

rr_status_t rr_srvtomb_restore(rr_server_group_t *g, const rr_topic_def_t *def)
{
	char dir[TOPIC_PATH_MAX];
	char tomb[TOPIC_PATH_MAX];
	rr_path_kind_t kind = RR_PATH_OTHER;
	rr_status_t st = rr_server_topic_dir(g, def->name, dir, sizeof(dir));

	if (st == RR_OK) {
		st = rr_srvtomb_path(g, def->topic_id, tomb, sizeof(tomb));
	}

	if (st != RR_OK) {
		return st;
	}

	st = rr_path_kind(tomb, &kind);

	if (st == RR_ERR_NOT_FOUND) {
		return RR_OK;
	}

	if (st == RR_OK) {
		st = rr_path_kind(dir, &kind);

		if (st == RR_OK) {
			RR_LOG_ERROR("a topic has both its folder and the folder of its drop, remove the one "
			             "that is wrong (topic_id = %u, folders %s and %s)",
			             (unsigned) def->topic_id, dir, tomb);
			return RR_ERR_EXISTS;
		}
	}

	if (st == RR_ERR_NOT_FOUND) {
		st = rr_file_rename(tomb, dir);
	}

	if (st == RR_OK) {
		st = rr_dir_sync(g->topics_dir);
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot move the folder of a topic dropped after the checkpoint back, status "
		             "%d (topic_id = %u, data_dir = %s)",
		             (int) st, (unsigned) def->topic_id, g->srv->cfg.global.data_dir);
		return st;
	}

	RR_LOG_INFO("the folder of a topic dropped after the checkpoint is back for the replay "
	            "(topic_id = %u)",
	            (unsigned) def->topic_id);
	return RR_OK;
}

void rr_srvtomb_clear(rr_server_group_t *g)
{
	rr_free(g->tombs);
	g->tombs = NULL;
	g->tomb_count = 0;
	g->tomb_cap = 0;
	g->ckpt_now = false;
}

#ifdef RR_TEST_HOOKS
void rr_server_test_drop_halt(rr_server_t *srv, uint32_t step)
{
	atomic_store(&srv->test_drop_halt, step);
}
#endif

static rr_status_t group_impact(const rr_server_group_t *g, uint32_t topic_id,
                                rr_server_drop_impact_t *out)
{
	const rr_meta_group_t *row = rr_apply_group_emptied(g->srv->cluster.replay.apply, topic_id);
	const char *const dirs[3] = {g->topics_dir, g->dir, g->files_dir};
	purge_t sizes = {0};

	if (row == NULL) {
		return RR_OK;
	}

	for (size_t i = 0; i < 3; i++) {
		rr_status_t st = dirs[i][0] == '\0' ? RR_OK : walk_tree(&sizes, dirs[i], size_file, false);

		if (st != RR_OK && st != RR_ERR_NOT_FOUND) {
			return st;
		}
	}

	memcpy(out->group, row->name, sizeof(out->group));
	out->group_bytes = sizes.bytes;
	return RR_OK;
}

/* A group not run here: what the cluster table knows, RR_ERR_NOT_FOUND for a group run here. */
static rr_status_t not_hosted_impact(const rr_server_t *srv, const char *name, uint32_t id,
                                     rr_server_drop_impact_t *out)
{
	const rr_apply_t *cl = srv->cluster.replay.apply;
	const rr_meta_group_t *row = rr_apply_group_emptied(cl, id);
	uint32_t group_id = 0;
	rr_topic_def_t def;

	if (rr_apply_topic_group(cl, id, &group_id) != RR_OK ||
	    !rr_srvmember_elsewhere(srv, group_id)) {
		return RR_ERR_NOT_FOUND;
	}

	if (rr_apply_topic_def(cl, id, &def) != RR_OK) {
		return RR_ERR_TIMEOUT;
	}

	memset(out, 0, sizeof(*out));
	out->topic_id = id;
	out->partitions = def.partition_count;
	out->acl_rules = (uint32_t) rr_acl_table_count_topic(rr_apply_acl(cl), name);
	out->not_hosted = true;

	if (row != NULL) {
		memcpy(out->group, row->name, sizeof(out->group));
	}

	return RR_OK;
}

rr_status_t rr_server_topic_drop_impact(rr_server_t *srv, const char *name,
                                        rr_server_drop_impact_t *out)
{
	rr_topic_def_t def;
	uint32_t id = 0;

	if (name == NULL || !rr_topic_name_valid(name)) {
		return RR_ERR_INVALID;
	}

	rr_server_group_t *g = rr_srvtopic_group_named(srv, name, &id);

	const rr_server_group_t *own =
	    g != NULL ? g : rr_server_group_find_data_const(srv, RR_GROUP_DEFAULT_ID);

	if ((own == NULL || !rr_consensus_is_leader(own->consensus)) &&
	    !rr_consensus_is_leader(srv->cluster.consensus)) {
		return RR_ERR_DENIED;
	}

	if (rr_apply_find_topic_name(srv->cluster.replay.apply, name, &id) != RR_OK) {
		return RR_ERR_NOT_FOUND;
	}

	if (g == NULL) {
		rr_status_t st = not_hosted_impact(srv, name, id, out);

		if (st != RR_ERR_NOT_FOUND) {
			return st;
		}
	}

	/* The topic is going, or it is not attached to its group on this node yet. */
	if (g == NULL || rr_srvtopic_drop_pending(srv, id) ||
	    rr_apply_topic_def(g->replay.apply, id, &def) != RR_OK) {
		return RR_ERR_TIMEOUT;
	}

	rr_apply_t *a = g->replay.apply;

	char dir[TOPIC_PATH_MAX];
	purge_t sizes = {.dir = dir};
	rr_status_t st = rr_server_topic_dir(g, name, dir, sizeof(dir));

	if (st == RR_OK) {
		st = walk_tree(&sizes, dir, size_file, false);
	}

	size_t prepared = 0;

	if (st == RR_OK) {
		st = rr_apply_prepared_topic_count(a, id, &prepared);
	}

	if (st != RR_OK) {
		return st;
	}

	const _Atomic uint64_t *visible = rr_apply_topic_visible(a, id);
	const _Atomic uint64_t *first = rr_apply_topic_first(a, id);
	uint64_t vis = atomic_load_explicit(visible, memory_order_acquire);
	uint64_t fst = atomic_load_explicit(first, memory_order_acquire);

	memset(out, 0, sizeof(*out));
	out->topic_id = id;
	out->partitions = def.partition_count;
	out->messages = vis > fst ? vis - fst : 0;
	out->bytes = sizes.bytes;
	out->acl_rules =
	    (uint32_t) rr_acl_table_count_topic(rr_apply_acl(srv->cluster.replay.apply), name);
	out->subscriptions = (uint32_t) rr_lease_table_count_topic(rr_apply_leases(a), id);
	out->cursors = (uint32_t) rr_cursor_table_count_topic(rr_apply_cursors(a), id);
	out->staged_txns = (uint32_t) rr_srvtxn_count_topic(srv, id);
	out->prepared_txns = (uint32_t) prepared;
	return group_impact(g, id, out);
}

static rr_status_t fill_payload(void *ctx, uint8_t *out, size_t len)
{
	size_t written = 0;
	rr_status_t st = rr_drop_encode(ctx, out, &written);

	return st == RR_OK && written != len ? RR_ERR_INVALID : st;
}

rr_status_t rr_server_topic_drop(rr_server_t *srv, const char *name, uint64_t *index)
{
	if (!rr_consensus_is_leader(srv->cluster.consensus)) {
		return RR_ERR_DENIED;
	}

	if (name == NULL || !rr_topic_name_valid(name)) {
		return RR_ERR_INVALID;
	}

	if (!rr_srvtopic_table_ready(srv) ||
	    srv->topic_drop_index > rr_consensus_applied_index(srv->cluster.consensus)) {
		return RR_ERR_TIMEOUT;
	}

	rr_drop_t d = {0};

	if (rr_apply_find_topic_name(srv->cluster.replay.apply, name, &d.topic_id) != RR_OK) {
		return RR_ERR_NOT_FOUND;
	}

	if (rr_server_queue_room(srv) == 0) {
		return RR_ERR_NOMEM;
	}

	memcpy(d.name, name, strlen(name));

	uint8_t probe[RR_DROP_PAYLOAD_MAX_BYTES];
	size_t size = 0;
	rr_status_t st = rr_drop_encode(&d, probe, &size);

	if (st == RR_OK) {
		st = rr_srvfull_propose(&srv->cluster, RR_TXLOG_TOPIC_DROP, size, fill_payload, &d, index);
	}

	if (st != RR_OK) {
		return st;
	}

	srv->topic_drop_index = *index;
	srv->topic_drop_id = d.topic_id;
	return RR_OK;
}
