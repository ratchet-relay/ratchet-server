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
#include "server_state_internal.h"

#define TOPIC_PATH_MAX (RR_PATH_MAX + RR_TOPIC_NAME_MAX + 48)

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
	uint64_t bytes = p->count_bytes ? rr_server_file_bytes(path) : 0;
	rr_status_t st = rr_file_unlink(path);

	if (st == RR_OK) {
		p->files++;
		p->bytes += bytes;
	}

	return st == RR_ERR_NOT_FOUND ? RR_OK : st;
}

/* Close the writers and take them out of the list that the server closes at the end. */
static void close_writers(rr_server_group_t *g, rr_segment_t *const *segments, uint32_t count)
{
	for (uint32_t p = 0; p < count; p++) {
		for (size_t i = 0; i < g->seg_count; i++) {
			if (g->segs[i] == segments[p]) {
				memmove(&g->segs[i], &g->segs[i + 1], (g->seg_count - i - 1) * sizeof(*g->segs));
				g->seg_count--;
				break;
			}
		}

		rr_segment_close(segments[p]);
	}
}

static rr_status_t remove_folder(const rr_server_group_t *g, const rr_topic_def_t *def, purge_t *p)
{
	char dir[TOPIC_PATH_MAX];
	rr_status_t st = rr_server_topic_dir(g, def->name, dir, sizeof(dir));

	if (st != RR_OK) {
		return st;
	}

	p->dir = dir;
	st = walk_tree(p, dir, purge_file, true);

	if (st == RR_OK) {
		st = rr_dir_remove(dir);
	}

	if (st == RR_OK) {
		st = rr_dir_sync(g->topics_dir);
	}

	return st;
}

rr_status_t rr_server_drop_files(void *ctx, const rr_topic_def_t *def,
                                 rr_segment_t *const *segments)
{
	rr_server_group_t *g = ctx;
	struct rr_server *srv = g->srv;
	rr_ext_drop_event_t ev = {0};
	purge_t purge = {0};

	ev.size = (uint32_t) sizeof(ev);
	ev.topic_id = def->topic_id;
	ev.partitions = def->partition_count;
	ev.start_us = rr_hooks_active() ? rr_hooks_now_us() : 0;
	ev.group_id = g->id;
	ev.group_role = ev.start_us != 0 ? rr_srvext_role(g) : 0u;
	purge.count_bytes = ev.start_us != 0;

	size_t ended = rr_srvsub_drop_topic(srv, def->topic_id);
	size_t rolled = rr_srvtxn_abort_topic(srv, def->topic_id);

	close_writers(g, segments, def->partition_count);

	/* The local tables must forget the topic too: the checkpoint saves the local cursors. */
	rr_cursor_table_t *local[] = {g->cur_local, g->cur_pending, g->sub_hw};

	for (size_t i = 0; i < sizeof(local) / sizeof(local[0]); i++) {
		if (local[i] != NULL) {
			rr_cursor_table_drop_topic(local[i], def->topic_id);
		}
	}

	/* The checkpoint must not name the topic before its files go: a restart would find them lost.
	 */
	rr_status_t st = rr_server_save_checkpoint(g);

	if (st != RR_OK) {
		RR_LOG_ERROR("the files of a dropped topic stay: the checkpoint was not saved, status %d "
		             "(topic_id = %u)",
		             (int) st, (unsigned) def->topic_id);
	} else {
		st = remove_folder(g, def, &purge);
	}

	rr_status_t est = rr_extblob_remove_topic(g->files_dir, def->topic_id);

	if (est != RR_OK) {
		RR_LOG_WARN(
		    "cannot delete the extension blobs of a dropped topic, status %d (topic_id = %u)",
		    (int) est, (unsigned) def->topic_id);
	}

	RR_LOG_INFO(
	    "topic files removed (topic_id = %u, subscriptions ended = %zu, transactions rolled "
	    "back = %zu, files = %u)",
	    (unsigned) def->topic_id, ended, rolled, (unsigned) purge.files);

	if (ev.start_us != 0) {
		ev.files = purge.files;
		ev.bytes = purge.bytes;
		rr_hooks_after_drop(&ev, st == RR_OK ? 0 : 1, rr_apply_ext_mask(def));
	}

	return st;
}

static rr_status_t size_file(purge_t *p, const char *path)
{
	p->bytes += rr_server_file_bytes(path);
	return RR_OK;
}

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
		st = rr_consensus_propose(srv->cluster.consensus, RR_TXLOG_TOPIC_DROP, size, fill_payload,
		                          &d, index);
	}

	if (st != RR_OK) {
		return st;
	}

	srv->topic_drop_index = *index;
	srv->topic_drop_id = d.topic_id;
	return RR_OK;
}
