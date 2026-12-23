/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/file_header.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/server/snapshot.h"
#include "ratchet/storage/metafile.h"
#include "ratchet/storage/segment_files.h"
#include "server_clock_internal.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

#define SNAP_PATH_MAX (RR_PATH_MAX + RR_TOPIC_NAME_MAX + 48)

_Static_assert(sizeof(rr_snapshot_file_t) == 56, "a manifest entry is 56 bytes");

static rr_status_t grow(void **buf, size_t *cap, size_t need, size_t unit, size_t first)
{
	if (need <= *cap) {
		return RR_OK;
	}

	size_t n = *cap == 0 ? first : *cap;

	while (n < need) {
		n *= 2;
	}

	void *p = rr_realloc(RR_MEM_SNAPSHOT, *buf, n * unit);

	if (p == NULL) {
		return RR_ERR_NOMEM;
	}

	*buf = p;
	*cap = n;

	return RR_OK;
}

rr_status_t rr_srvsnap_add_file(rr_snapshot_t *s, const char *rel, uint64_t length, uint8_t flags,
                                const uint8_t *dek)
{
	size_t len = strlen(rel);
	rr_status_t st = RR_OK;

	if (s->file_count >= RR_SNAPSHOT_FILES_MAX) {
		return RR_ERR_LIMIT;
	}

	st = grow((void **) &s->files, &s->file_cap, s->file_count + 1, sizeof(*s->files), 64);

	if (st == RR_OK) {
		st = grow((void **) &s->names, &s->names_cap, s->names_len + len, 1, 4096);
	}

	if (st != RR_OK) {
		return st;
	}

	rr_snapshot_file_t *f = &s->files[s->file_count];

	memset(f, 0, sizeof(*f));
	f->length = length;
	f->stream_off = s->stream_len;
	f->name_off = (uint32_t) s->names_len;
	f->name_len = (uint16_t) len;
	memcpy(s->names + s->names_len, rel, len);
	s->names_len += len;

	f->flags = flags;

	if (dek != NULL) {
		f->flags |= RR_SNAPSHOT_FILE_ENCRYPTED;
		memcpy(f->dek, dek, RR_KEY_BYTES);
	}

	s->stream_len += rr_srvsnap_record_len(f) + length;
	s->file_count++;

	return RR_OK;
}

/* Check the header of an open segment file and unwrap its key when it has one. */
static rr_status_t read_header(const struct rr_server *srv, const rr_meta_topic_t *t,
                               const rr_file_t *f, uint64_t base, uint8_t dek[RR_KEY_BYTES],
                               bool *encrypted)
{
	uint8_t raw[RR_FILE_HEADER_BYTES];
	rr_file_header_t h;
	size_t n = 0;
	rr_status_t st = rr_file_pread(f, raw, sizeof(raw), 0, &n);

	if (st != RR_OK) {
		return st;
	}

	if (n < sizeof(raw)) {
		return RR_ERR_CORRUPT;
	}

	st = rr_file_header_decode(raw, &h);

	if (st != RR_OK) {
		return st == RR_ERR_INVALID ? RR_ERR_CORRUPT : st;
	}

	if (h.type != RR_FILE_TYPE_SEGMENT || h.topic_id != t->topic_id || h.base_offset != base) {
		return RR_ERR_CORRUPT;
	}

	*encrypted = (h.flags & RR_FILE_FLAG_ENCRYPTED) != 0;

	if (*encrypted != (t->encrypted != 0)) {
		return RR_ERR_CORRUPT;
	}

	if (!*encrypted) {
		return RR_OK;
	}

	if (!srv->has_kek) {
		return RR_ERR_INVALID;
	}

	return rr_crypto_unwrap_key(srv->kek, h.wrapped_dek, dek);
}

/* recorded is the length that the checkpoint saw, or 0 for a finished file. */
static rr_status_t add_segment(const struct rr_server *srv, rr_snapshot_t *s,
                               const rr_meta_topic_t *t, uint32_t part, const char *dir,
                               uint64_t base, uint64_t recorded)
{
	char path[SNAP_PATH_MAX];
	char rel[SNAP_PATH_MAX];
	uint8_t dek[RR_KEY_BYTES];
	bool encrypted = false;
	uint64_t size = 0;
	rr_file_t f;

	if (rr_segment_file_path(dir, part, base, path, sizeof(path)) != RR_OK ||
	    rr_segment_file_path(t->name, part, base, rel, sizeof(rel)) != RR_OK) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_file_open(path, RR_FILE_READ, &f);

	if (st != RR_OK) {
		RR_LOG_ERROR("snapshot: topic %s partition %u: cannot open %s, status %d", t->name,
		             (unsigned) part, path, (int) st);

		return st == RR_ERR_NOT_FOUND ? RR_ERR_CORRUPT : st;
	}

	st = rr_file_size(&f, &size);

	if (st == RR_OK && (size < RR_FILE_HEADER_BYTES || (recorded != 0 && size < recorded))) {
		RR_LOG_ERROR("snapshot: topic %s partition %u: %s has %llu bytes, the checkpoint recorded "
		             "%llu",
		             t->name, (unsigned) part, path, (unsigned long long) size,
		             (unsigned long long) recorded);
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		st = read_header(srv, t, &f, base, dek, &encrypted);

		if (st != RR_OK) {
			RR_LOG_ERROR("snapshot: topic %s partition %u: bad header in %s, status %d", t->name,
			             (unsigned) part, path, (int) st);
		}
	}

	rr_file_close(&f);

	if (st == RR_OK) {
		st =
		    rr_srvsnap_add_file(s, rel, recorded != 0 ? recorded : size, 0, encrypted ? dek : NULL);
	}

	rr_crypto_cleanse(dek, sizeof(dek));

	return st;
}

static rr_status_t add_partition(const struct rr_server *srv, rr_snapshot_t *s,
                                 const rr_meta_topic_t *t, uint32_t part, const char *dir)
{
	uint64_t *bases = NULL;
	size_t count = 0;
	rr_status_t st = rr_segment_list(dir, part, &bases, &count);
	uint64_t next = t->next_offsets[part];
	uint64_t recorded = t->active_bytes[part];
	size_t active = count;

	if (st != RR_OK) {
		RR_LOG_ERROR("snapshot: topic %s partition %u: cannot list the files, status %d", t->name,
		             (unsigned) part, (int) st);

		return st;
	}

	if (count == 0 || recorded == 0) {
		RR_LOG_ERROR("snapshot: topic %s partition %u: %s", t->name, (unsigned) part,
		             count == 0 ? "no segment file"
		                        : "the checkpoint did not record the file length");
		rr_free(bases);

		return RR_ERR_CORRUPT;
	}

	/* A file that starts at next is a later roll, unless no older file exists. */
	for (size_t i = count; i > 0 && active == count; i--) {
		if (bases[i - 1] < next) {
			active = i - 1;
		}
	}

	for (size_t i = count; i > 0 && active == count; i--) {
		if (bases[i - 1] <= next) {
			active = i - 1;
		}
	}

	if (active == count) {
		RR_LOG_ERROR("snapshot: topic %s partition %u: no file at or below offset %llu", t->name,
		             (unsigned) part, (unsigned long long) next);
		rr_free(bases);

		return RR_ERR_CORRUPT;
	}

	for (size_t i = 0; i <= active && st == RR_OK; i++) {
		st = add_segment(srv, s, t, part, dir, bases[i], i == active ? recorded : 0);
	}

	rr_free(bases);

	return st;
}

static rr_status_t add_topic(const rr_server_group_t *g, rr_snapshot_t *s, const rr_meta_topic_t *t)
{
	const struct rr_server *srv = g->srv;
	char dir[SNAP_PATH_MAX];
	rr_path_kind_t kind = RR_PATH_OTHER;

	if (t->name[0] == '\0') {
		RR_LOG_ERROR("snapshot: topic id %u has no saved name", (unsigned) t->topic_id);

		return RR_ERR_CORRUPT;
	}

	if (rr_srvtomb_topic_dir(g, t->name, strlen(t->name), dir, sizeof(dir)) != RR_OK) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_path_kind(dir, &kind);

	if (st != RR_OK || kind != RR_PATH_DIR) {
		RR_LOG_ERROR("snapshot: topic %s has no folder (data_dir = %s)", t->name,
		             srv->cfg.global.data_dir);

		return RR_ERR_CORRUPT;
	}

	for (uint32_t p = 0; p < t->partition_count && st == RR_OK; p++) {
		st = add_partition(srv, s, t, p, dir);
	}

	return st;
}

static rr_status_t read_meta_bytes(const rr_server_group_t *g, rr_snapshot_t *s)
{
	char path[SNAP_PATH_MAX];
	uint64_t size = 0;
	size_t got = 0;
	rr_file_t f;

	if (snprintf(path, sizeof(path), "%s/meta.mta", g->dir) >= (int) sizeof(path)) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_file_open(path, RR_FILE_READ, &f);

	if (st != RR_OK) {
		return st;
	}

	st = rr_file_size(&f, &size);

	if (st == RR_OK && (size == 0 || size > RR_META_MAX_BYTES)) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		s->meta = rr_alloc(RR_MEM_SNAPSHOT, (size_t) size);
		st = s->meta == NULL ? RR_ERR_NOMEM : rr_file_pread(&f, s->meta, (size_t) size, 0, &got);
	}

	if (st == RR_OK && got != (size_t) size) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		s->meta_len = (size_t) size;
	}

	rr_file_close(&f);

	return st;
}

rr_status_t rr_srvsnap_build(rr_server_group_t *g, rr_snapshot_t *out)
{
	bool has_files = g->id != RR_GROUP_CLUSTER_ID;
	rr_meta_t m;
	rr_status_t st = RR_OK;

	memset(out, 0, sizeof(*out));
	out->index = rr_consensus_snapshot_index(g->consensus);
	out->term = rr_consensus_snapshot_term(g->consensus);

	if (out->index == 0 || out->term == 0) {
		return RR_ERR_NOT_FOUND;
	}

	st = rr_meta_load(g->dir, g->id, &m);

	if (st == RR_OK && m.applied_index != out->index) {
		RR_LOG_ERROR("snapshot: meta.mta is at index %llu, the snapshot index is %llu",
		             (unsigned long long) m.applied_index, (unsigned long long) out->index);
		st = RR_ERR_CONFLICT;
	}

	/* A PREPARE payload is in the log only, and a joiner starts its log after the snapshot. */
	if (st == RR_OK && m.prepared_count > 0) {
		RR_LOG_WARN("snapshot: the checkpoint at index %llu holds %zu prepared transactions, the "
		            "oldest is %u:%llu: no snapshot is sent until they are decided and the next "
		            "checkpoint is saved (prepared_txn_max_age = %llu ms)",
		            (unsigned long long) out->index, m.prepared_count, (unsigned) g->id,
		            (unsigned long long) m.prepared[0].index,
		            (unsigned long long) g->srv->cfg.global.prepared_txn_max_age_ms);
		st = RR_ERR_CONFLICT;
	}

	if (st == RR_OK) {
		out->group_id = m.group_id;
		st = read_meta_bytes(g, out);
		out->stream_len = RR_SNAPSHOT_HEAD_BYTES + out->meta_len;
	}

	for (size_t i = 0; has_files && i < m.topic_count && st == RR_OK; i++) {
		st = add_topic(g, out, &m.topics[i]);
	}

	if (st == RR_OK) {
		st = rr_srvsnap_stage_add(g, out);
	}

	rr_meta_free(&m);

	if (st != RR_OK) {
		rr_snapshot_free(out);
	}

	return st;
}

rr_status_t rr_snapshot_build(rr_server_t *srv, uint32_t group_id, rr_snapshot_t *out)
{
	rr_server_group_t *g = rr_server_group_find_data(srv, group_id);

	if (g == NULL) {
		memset(out, 0, sizeof(*out));
		return RR_ERR_NOT_FOUND;
	}

	return rr_srvsnap_build(g, out);
}

void rr_snapshot_free(rr_snapshot_t *s)
{
	if (s->files != NULL) {
		rr_crypto_cleanse(s->files, s->file_cap * sizeof(*s->files));
	}

	rr_free(s->files);
	rr_free(s->names);
	rr_free(s->meta);
	memset(s, 0, sizeof(*s));
}

const char *rr_snapshot_file_name(const rr_snapshot_t *s, size_t i)
{
	return s->names + s->files[i].name_off;
}

rr_status_t rr_srvsnap_acquire(rr_server_group_t *g, const rr_snapshot_t **out)
{
	uint64_t now = 0;

	if (rr_srvclock_us(&now) == RR_OK) {
		g->snap_used_us = now;
	}

	if (g->snap != NULL && g->snap->index != rr_consensus_snapshot_index(g->consensus)) {
		rr_srvsnap_release(g);
	}

	if (g->snap == NULL) {
		rr_snapshot_t *s = RR_NEW(RR_MEM_SNAPSHOT, rr_snapshot_t);

		if (s == NULL) {
			return RR_ERR_NOMEM;
		}

		rr_status_t st = rr_srvsnap_build(g, s);

		if (st != RR_OK) {
			rr_free(s);

			return st;
		}

		g->snap = s;
	}

	*out = g->snap;

	return RR_OK;
}

void rr_srvsnap_release(rr_server_group_t *g)
{
	if (g->snap != NULL) {
		rr_snapshot_free(g->snap);
		rr_free(g->snap);
		g->snap = NULL;
		rr_srvsnap_stage_clean(g);
	}
}

rr_status_t rr_snapshot_acquire(rr_server_t *srv, uint32_t group_id, const rr_snapshot_t **out)
{
	rr_server_group_t *g = rr_server_group_find_data(srv, group_id);

	if (g == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	return rr_srvsnap_acquire(g, out);
}

void rr_snapshot_release(rr_server_t *srv, uint32_t group_id)
{
	rr_server_group_t *g = rr_server_group_find_data(srv, group_id);

	if (g != NULL) {
		rr_srvsnap_release(g);
	}
}

bool rr_srvsnap_pinned(const rr_server_group_t *g, const char *topic, uint32_t part, uint64_t base)
{
	char rel[SNAP_PATH_MAX];

	if (g->snap == NULL || rr_segment_file_path(topic, part, base, rel, sizeof(rel)) != RR_OK) {
		return false;
	}

	size_t len = strlen(rel);

	for (size_t i = 0; i < g->snap->file_count; i++) {
		const rr_snapshot_file_t *f = &g->snap->files[i];

		if ((f->flags & RR_SNAPSHOT_FILE_STAGED) == 0 && f->name_len == len &&
		    memcmp(rr_snapshot_file_name(g->snap, i), rel, len) == 0) {
			return true;
		}
	}

	return false;
}
