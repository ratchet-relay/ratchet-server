/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/platform/dir.h"
#include "ratchet/server/server.h"
#include "ratchet/storage/segment_files.h"
#include "ratchet/storage/seqindex.h"
#include "server_state_internal.h"

#define TOPIC_PATH_MAX (RR_PATH_MAX + RR_TOPIC_NAME_MAX + 48)

static rr_status_t keep_segment(rr_server_group_t *g, rr_segment_t *seg)
{
	if (g->seg_count == g->seg_cap) {
		size_t cap = g->seg_cap == 0 ? 16 : g->seg_cap * 2;
		rr_segment_t **p = rr_realloc(RR_MEM_SEGMENT, g->segs, cap * sizeof(*p));

		if (p == NULL) {
			rr_segment_close(seg);
			return RR_ERR_NOMEM;
		}

		g->segs = p;
		g->seg_cap = cap;
	}

	g->segs[g->seg_count++] = seg;
	return RR_OK;
}

rr_status_t rr_server_topic_dir(const rr_server_group_t *g, const char *topic, char *out,
                                size_t cap)
{
	int n = snprintf(out, cap, "%s/%s", g->topics_dir, topic);

	return n < 0 || (size_t) n >= cap ? RR_ERR_INVALID : RR_OK;
}

static rr_status_t make_segment(uint32_t group_id, const char *path, uint32_t topic_id,
                                uint32_t part, uint64_t base, const uint8_t *kek,
                                rr_segment_t **out)
{
	rr_segment_config_t cfg = {0};

	cfg.path = path;
	cfg.group_id = group_id;
	cfg.segment_id = part;
	cfg.base_offset = base;
	cfg.partition_map_version = 1;
	cfg.topic_id = topic_id;
	cfg.kek = kek;
	return rr_segment_create(&cfg, out);
}

/* Open the newest segment of the partition, or make the first one. */
static rr_status_t open_partition(rr_server_group_t *g, const rr_topic_def_t *def, const char *dir,
                                  uint32_t part, const uint8_t *kek, uint64_t synced_next,
                                  rr_segment_t **out, bool *created)
{
	struct rr_server *srv = g->srv;
	char path[TOPIC_PATH_MAX];
	char pdir[TOPIC_PATH_MAX];
	uint64_t *bases = NULL;
	size_t count = 0;
	rr_status_t st = rr_segment_list(dir, part, &bases, &count);
	uint64_t base = st == RR_OK && count > 0 ? bases[count - 1] : 0;

	rr_free(bases);

	if (st == RR_OK) {
		st = rr_segment_part_dir(dir, part, pdir, sizeof(pdir));
	}

	if (st == RR_OK) {
		st = rr_dir_create(pdir);
	}

	if (st == RR_OK) {
		st = rr_segment_file_path(dir, part, base, path, sizeof(path));
	}

	if (st == RR_OK && count > 0) {
		bool dropped = false;

		st = rr_segment_drop_torn(path, base, synced_next, &dropped);
		*created = *created || dropped;
	}

	rr_segment_t *seg = NULL;
	bool fresh = false;

	if (st == RR_OK) {
		st = rr_segment_open(path, 0, kek, synced_next, &seg);
		fresh = st == RR_ERR_NOT_FOUND;
	}

	if (fresh) {
		st = make_segment(g->id, path, def->topic_id, part, base, kek, &seg);
		*created = *created || st == RR_OK;
	}

	if (st == RR_OK && rr_segment_topic_id(seg) != def->topic_id) {
		RR_LOG_ERROR("the folder of the topic holds files of another topic, remove it "
		             "(topic_id = %u, partition = %u, file topic id = %u, data_dir = %s)",
		             (unsigned) def->topic_id, (unsigned) part, (unsigned) rr_segment_topic_id(seg),
		             srv->cfg.global.data_dir);
		rr_segment_close(seg);
		st = RR_ERR_EXISTS;
		seg = NULL;
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot open a topic segment, status %d (topic_id = %u, partition = %u, "
		             "synced below offset %llu, data_dir = %s)",
		             (int) st, (unsigned) def->topic_id, (unsigned) part,
		             (unsigned long long) synced_next, srv->cfg.global.data_dir);
		return st;
	}

	*out = seg;
	return keep_segment(g, seg);
}

rr_status_t rr_server_open_topic(void *ctx, const rr_topic_def_t *def, const uint64_t *synced_next,
                                 rr_segment_t **segments)
{
	rr_server_group_t *g = ctx;
	struct rr_server *srv = g->srv;
	char dir[TOPIC_PATH_MAX];

	if (rr_server_topic_dir(g, def->name, dir, sizeof(dir)) != RR_OK) {
		return RR_ERR_INVALID;
	}

	if (def->encrypted && !srv->has_kek) {
		RR_LOG_ERROR(
		    "topic %u is encrypted but the server has no key (file_encryption_enabled = false)",
		    (unsigned) def->topic_id);
		return RR_ERR_INVALID;
	}

	uint32_t swept = 0;
	rr_status_t st = rr_server_sweep_folder(g, dir, def->topic_id, &swept);

	if (st == RR_OK) {
		st = rr_dir_create_all(dir);
	}

#ifdef RR_TEST_HOOKS
	if (st == RR_OK && srv->test_topic_gap != NULL) {
		srv->test_topic_gap(srv->test_topic_gap_ctx, dir);
	}
#endif

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot create the topic folder, status %d (data_dir = %s)", (int) st,
		             srv->cfg.global.data_dir);
		return st;
	}

	const uint8_t *kek = def->encrypted ? srv->kek : NULL;
	bool created = false;

	for (uint32_t p = 0; p < def->partition_count && st == RR_OK; p++) {
		st = open_partition(g, def, dir, p, kek, synced_next != NULL ? synced_next[p] : 0,
		                    &segments[p], &created);
	}

	for (uint32_t p = 0; p < def->partition_count && st == RR_OK; p++) {
		uint32_t built = 0;
		rr_status_t ist = rr_segment_seal_indexes(dir, p, &built);

		if (ist == RR_OK && built > 0) {
			char pdir[TOPIC_PATH_MAX];

			ist = rr_segment_part_dir(dir, p, pdir, sizeof(pdir));
			ist = ist == RR_OK ? rr_dir_sync(pdir) : ist;
		}

		if (ist != RR_OK) {
			RR_LOG_WARN("cannot make the sequence indexes of a partition, reads scan its files "
			            "(status %d, topic_id = %u, partition = %u)",
			            (int) ist, (unsigned) def->topic_id, (unsigned) p);
		}
	}

	/* A new file must survive a crash, because the checkpoint can already name the topic. */
	for (uint32_t p = 0; p < def->partition_count && st == RR_OK && created; p++) {
		char pdir[TOPIC_PATH_MAX];

		st = rr_segment_part_dir(dir, p, pdir, sizeof(pdir));

		if (st == RR_OK) {
			st = rr_dir_sync(pdir);
		}
	}

	if (st == RR_OK && created) {
		st = rr_dir_sync(dir);
	}

	if (st == RR_OK && created) {
		st = rr_dir_sync(g->topics_dir);
	}

	return st;
}

/* The sequence index of a file that was just sealed. It is a speed-up: a failure only logs. */
static void seal_index(const rr_topic_def_t *def, uint32_t part, const rr_segment_t *old,
                       const char *dir, const char *pdir)
{
	char seg[TOPIC_PATH_MAX];
	char idx[TOPIC_PATH_MAX];
	uint64_t base = rr_segment_base_offset(old);
	rr_status_t st = rr_seqindex_path(dir, part, base, idx, sizeof(idx));

	if (st == RR_OK) {
		st = rr_segment_seqindex_write(old, idx);

		if (st == RR_ERR_NOT_FOUND) {
			RR_LOG_WARN("the sequence index entries of a sealed file are incomplete, reading the "
			            "file to make its index (topic_id = %u, partition = %u)",
			            (unsigned) def->topic_id, (unsigned) part);
			st = rr_segment_file_path(dir, part, base, seg, sizeof(seg));

			if (st == RR_OK) {
				st = rr_seqindex_build(seg, idx);
			}
		}
	}

	if (st == RR_OK) {
		st = rr_dir_sync(pdir);
	}

	if (st != RR_OK) {
		RR_LOG_WARN("cannot make the sequence index of a sealed file, reads scan the file (status "
		            "%d, topic_id = %u, partition = %u)",
		            (int) st, (unsigned) def->topic_id, (unsigned) part);
	}
}

static rr_status_t roll_segment(rr_server_group_t *g, const rr_topic_def_t *def, uint32_t part,
                                rr_segment_t *old, rr_segment_t **fresh)
{
	struct rr_server *srv = g->srv;
	char dir[TOPIC_PATH_MAX];
	char path[TOPIC_PATH_MAX];
	uint64_t base = rr_segment_next_offset(old);
	rr_segment_t *seg = NULL;
	char pdir[TOPIC_PATH_MAX];
	rr_status_t st = rr_server_topic_dir(g, def->name, dir, sizeof(dir));

	if (st == RR_OK) {
		st = rr_segment_part_dir(dir, part, pdir, sizeof(pdir));
	}

	if (st == RR_OK) {
		st = rr_segment_file_path(dir, part, base, path, sizeof(path));
	}

	/* The reader goes on to the new file once it exists, so the old one must be complete first. */
	if (st == RR_OK) {
		st = rr_segment_sync(old);
	}

	if (st == RR_OK) {
		st = make_segment(g->id, path, def->topic_id, part, base, def->encrypted ? srv->kek : NULL,
		                  &seg);
	}

	if (st == RR_OK) {
		st = rr_dir_sync(pdir);
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot start a new topic segment, status %d (topic_id = %u, partition = %u, "
		             "data_dir = %s, file = %s)",
		             (int) st, (unsigned) def->topic_id, (unsigned) part, srv->cfg.global.data_dir,
		             path);
		rr_segment_close(seg);
		return st;
	}

	seal_index(def, part, old, dir, pdir);

	for (size_t i = 0; i < g->seg_count; i++) {
		if (g->segs[i] == old) {
			g->segs[i] = seg;
			rr_segment_close(old);
			*fresh = seg;
			return RR_OK;
		}
	}

	*fresh = seg;
	return keep_segment(g, seg);
}

#ifdef RR_TEST_HOOKS
void rr_server_test_topic_open_gap(rr_server_t *srv, rr_server_test_topic_gap_fn fn, void *ctx)
{
	srv->test_topic_gap = fn;
	srv->test_topic_gap_ctx = ctx;
}
#endif

rr_status_t rr_server_roll_segment(void *ctx, const rr_topic_def_t *def, uint32_t part,
                                   rr_segment_t *old, rr_segment_t **fresh)
{
	const rr_server_group_t *g = ctx;
	rr_ext_roll_event_t ev = {0};

	ev.size = (uint32_t) sizeof(ev);
	ev.topic_id = def->topic_id;
	ev.partition = part;
	ev.base_offset = rr_segment_next_offset(old);
	ev.closed_bytes = rr_segment_size_bytes(old);
	ev.start_us = rr_hooks_active() ? rr_hooks_now_us() : 0;
	ev.group_id = g->id;
	ev.group_role = ev.start_us != 0 ? rr_srvext_role(g) : 0u;

	rr_status_t st = roll_segment(ctx, def, part, old, fresh);

	if (ev.start_us != 0) {
		rr_hooks_after_roll(&ev, st == RR_OK ? 0 : 1, rr_apply_ext_mask(def));
	}

	return st;
}

void rr_server_close_segments(rr_server_group_t *g)
{
	for (size_t i = 0; i < g->seg_count; i++) {
		rr_segment_close(g->segs[i]);
	}

	rr_free(g->segs);
	g->segs = NULL;
	g->seg_count = 0;
	g->seg_cap = 0;
}

static rr_status_t resolve(struct rr_server *srv, const rr_server_topic_spec_t *spec,
                           rr_topic_def_t *def)
{
	const rr_topic_defaults_t *d = &srv->cfg.topic_defaults;
	uint64_t max_message =
	    spec->max_message_bytes != 0 ? spec->max_message_bytes : d->max_message_bytes;

	if (max_message > UINT32_MAX || spec->name == NULL ||
	    strnlen(spec->name, sizeof(def->name)) >= sizeof(def->name)) {
		return RR_ERR_INVALID;
	}

	uint64_t segment = spec->segment_bytes != 0 ? spec->segment_bytes : d->segment_bytes;

	if (segment < srv->cfg.global.segment_bytes_min) {
		return RR_ERR_INVALID;
	}

	memset(def, 0, sizeof(*def));
	def->partition_count = spec->partition_count != 0 ? spec->partition_count : d->partitions;
	def->segment_bytes = spec->segment_bytes != 0 ? spec->segment_bytes : d->segment_bytes;
	def->max_message_bytes = (uint32_t) max_message;
	def->retention_ms = spec->retention_ms == RR_SERVER_RETENTION_FOREVER ? 0
	                    : spec->retention_ms != 0                         ? spec->retention_ms
	                                                                      : d->retention_ms;
	memcpy(def->name, spec->name, strlen(spec->name));

	if (spec->extension_count > RR_TOPIC_EXTS_MAX) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < spec->extension_count; i++) {
		rr_status_t st = rr_server_ext_row(spec->extensions[i], &def->exts[i]);

		if (st != RR_OK) {
			return st;
		}

		def->ext_count++;
	}

	if (spec->extension_count != 0) {
		rr_status_t st =
		    rr_srvextl_precheck(srv, spec->extensions, spec->extension_count, spec->force);

		if (st != RR_OK) {
			return st;
		}
	}

	switch (spec->encryption) {
		case RR_SERVER_TOPIC_ENC_DEFAULT:
			def->encrypted = d->encryption_enabled ? 1 : 0;
			return RR_OK;
		case RR_SERVER_TOPIC_ENC_ON:
			def->encrypted = 1;
			return RR_OK;
		case RR_SERVER_TOPIC_ENC_OFF:
			def->encrypted = 0;
			return RR_OK;
		default:
			return RR_ERR_INVALID;
	}
}

typedef struct create_ctx {
	rr_topic_def_t def;
	const char *new_group; /* "" for a group that exists */
} create_ctx_t;

/* A lower max_groups keeps the groups that exist. */
static bool group_room(const struct rr_server *srv)
{
	size_t groups = rr_apply_group_count(srv->cluster.replay.apply);
	rr_net_settings_t s;

	rr_server_settings_get(srv, &s);

	if (groups >= s.max_groups) {
		RR_LOG_WARN("a new group was refused: the cluster has %zu data groups (max_groups = %llu)",
		            groups, (unsigned long long) s.max_groups);
		return false;
	}

	return true;
}

/* Set the group of a new topic. A new group gets the next id. */
static rr_status_t pick_group(const struct rr_server *srv, const rr_server_topic_spec_t *spec,
                              create_ctx_t *c)
{
	const rr_apply_t *a = srv->cluster.replay.apply;
	const char *name = spec->group == NULL ? RR_GROUP_DEFAULT_NAME : spec->group;
	const rr_meta_group_t *emptied = rr_apply_group_emptied(a, srv->topic_drop_id);
	rr_status_t st = rr_apply_group_find(a, name, &c->def.group_id);

	c->new_group = "";

	if (spec->create_group && strcmp(name, RR_GROUP_CLUSTER_NAME) == 0) {
		return RR_ERR_EXISTS;
	}

	/* A drop that is not applied yet deletes the group. */
	if (st == RR_OK && emptied != NULL && emptied->id == c->def.group_id &&
	    rr_srvtopic_drop_pending(srv, srv->topic_drop_id)) {
		return RR_ERR_TIMEOUT;
	}

	if (!spec->create_group) {
		return st;
	}

	if (st == RR_OK) {
		return RR_ERR_EXISTS;
	}

	c->new_group = name;
	c->def.group_id = rr_apply_group_next_id(a);

	if (!rr_topic_name_valid(name)) {
		return RR_ERR_INVALID;
	}

	return c->def.group_id == 0 || !group_room(srv) ? RR_ERR_LIMIT : RR_OK;
}

static rr_status_t fill_payload(void *ctx, uint8_t *out, size_t len)
{
	const create_ctx_t *c = ctx;
	size_t written = 0;
	rr_status_t st = rr_topic_create_encode(&c->def, c->new_group, out, &written);

	return st == RR_OK && written != len ? RR_ERR_INVALID : st;
}

rr_status_t rr_server_topic_create(rr_server_t *srv, const rr_server_topic_spec_t *spec,
                                   uint32_t *topic_id, uint64_t *index)
{
	if (!rr_consensus_is_leader(srv->cluster.consensus)) {
		return RR_ERR_DENIED;
	}

	create_ctx_t c;
	rr_topic_def_t *def = &c.def;
	rr_status_t st = resolve(srv, spec, def);

	if (st == RR_ERR_EXT_MISSING || st == RR_ERR_TIMEOUT) {
		return st;
	}

	if (st != RR_OK || !rr_topic_name_valid(def->name)) {
		return RR_ERR_INVALID;
	}

	if (!rr_srvtopic_table_ready(srv) ||
	    srv->topic_create_index > rr_consensus_applied_index(srv->cluster.consensus)) {
		return RR_ERR_TIMEOUT;
	}

	uint32_t other = 0;

	if (rr_apply_find_topic_name(srv->cluster.replay.apply, def->name, &other) == RR_OK) {
		return RR_ERR_EXISTS;
	}

	st = pick_group(srv, spec, &c);

	if (st != RR_OK) {
		return st;
	}

	def->topic_id = rr_apply_next_topic_id(srv->cluster.replay.apply);

	if ((def->encrypted && !srv->has_kek) || rr_topic_def_check(def) != RR_OK) {
		return RR_ERR_INVALID;
	}

	if (rr_server_queue_room(srv) == 0) {
		return RR_ERR_NOMEM;
	}

	uint8_t probe[RR_TOPIC_CREATE_MAX_BYTES];
	size_t size = 0;

	st = rr_topic_create_encode(def, c.new_group, probe, &size);

	if (st == RR_OK) {
		st =
		    rr_srvfull_propose(&srv->cluster, RR_TXLOG_TOPIC_CREATE, size, fill_payload, &c, index);
	}

	if (st != RR_OK) {
		return st;
	}

	srv->topic_create_index = *index;
	*topic_id = def->topic_id;
	return RR_OK;
}

rr_server_group_t *rr_srvtopic_group(const struct rr_server *srv, uint32_t topic_id)
{
	rr_server_group_t *g = srv->groups;

	while (g != NULL && !rr_apply_has_topic(g->replay.apply, topic_id)) {
		g = g->next;
	}

	return g;
}

rr_server_group_t *rr_srvtopic_group_named(const struct rr_server *srv, const char *name,
                                           uint32_t *topic_id)
{
	rr_server_group_t *g = srv->groups;

	while (g != NULL && rr_apply_find_topic_name(g->replay.apply, name, topic_id) != RR_OK) {
		g = g->next;
	}

	return g;
}

rr_status_t rr_server_topic_find(const rr_server_t *srv, const char *name, uint32_t *topic_id)
{
	return rr_srvtopic_group_named(srv, name, topic_id) != NULL ? RR_OK : RR_ERR_NOT_FOUND;
}
