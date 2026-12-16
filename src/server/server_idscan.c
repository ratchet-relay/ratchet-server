/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/platform/dir.h"
#include "ratchet/storage/idindex.h"
#include "ratchet/storage/segment.h"
#include "ratchet/storage/segment_files.h"
#include "server_state_internal.h"

#define TOPIC_PATH_MAX (RR_PATH_MAX + RR_TOPIC_NAME_MAX + 48)

rr_status_t rr_server_write_id_index(void *ctx, const rr_topic_def_t *def, uint32_t part,
                                     uint64_t base_offset, rr_idindex_entry_t *entries, size_t n,
                                     rr_idindex_t **out)
{
	rr_server_group_t *g = ctx;
	struct rr_server *srv = g->srv;
	const uint8_t *kek = def->encrypted ? srv->kek : NULL;
	char dir[TOPIC_PATH_MAX];
	char path[TOPIC_PATH_MAX];
	char pdir[TOPIC_PATH_MAX];
	rr_status_t st = rr_server_topic_dir(g, def->name, dir, sizeof(dir));

	if (st == RR_OK) {
		st = rr_segment_part_dir(dir, part, pdir, sizeof(pdir));
	}

	if (st == RR_OK) {
		st = rr_idindex_path(dir, part, base_offset, path, sizeof(path));
	}

	if (st == RR_OK) {
		rr_idindex_config_t cfg = {.path = path,
		                           .group_id = g->id,
		                           .topic_id = def->topic_id,
		                           .partition = part,
		                           .base_offset = base_offset,
		                           .kek = kek};

		st = rr_idindex_write(&cfg, entries, n);
	}

	if (st == RR_OK) {
		st = rr_dir_sync(pdir);
	}

	if (st == RR_OK) {
		st = rr_idindex_open(path, kek, out);
	}

	return st;
}

/* The ids of a segment file with a sequence in [first, end), in a growing array. */
typedef struct collected {
	rr_idindex_entry_t *list;
	size_t count;
	size_t cap;
} collected_t;

static rr_status_t collect_one(void *ctx, uint64_t seq, const uint8_t *id)
{
	collected_t *c = ctx;

	if (c->count == c->cap) {
		size_t cap = c->cap == 0 ? 1024 : c->cap * 2;
		rr_idindex_entry_t *p = rr_realloc(RR_MEM_INDEX, c->list, cap * sizeof(*p));

		if (p == NULL) {
			return RR_ERR_NOMEM;
		}

		c->list = p;
		c->cap = cap;
	}

	memcpy(c->list[c->count].id, id, RR_IDEM_KEY_BYTES);
	c->list[c->count].seq = seq;
	c->count++;
	return RR_OK;
}

typedef rr_status_t (*id_visit_t)(void *ctx, uint64_t seq, const uint8_t *id);

static rr_status_t scan_file(const char *path, const uint8_t *kek, uint64_t first, uint64_t end,
                             id_visit_t visit, void *ctx)
{
	rr_segment_reader_t *r = NULL;
	rr_status_t st = rr_segment_reader_open(path, kek, &r);
	bool got = true;

	while (st == RR_OK && got) {
		rr_block_view_t bv;

		st = rr_segment_reader_next(r, &bv, &got);

		if (st != RR_OK || !got) {
			break;
		}

		size_t pos = 0;

		for (uint32_t i = 0; st == RR_OK && i < bv.hdr.record_count; i++) {
			rr_record_t rec;
			size_t used = 0;

			st = rr_record_decode(bv.records + pos, bv.records_len - pos, &rec, &used);

			if (st != RR_OK) {
				break;
			}

			pos += used;

			uint64_t seq = bv.hdr.base_seq + rec.seq_delta;

			if (seq >= first && seq < end) {
				st = visit(ctx, seq, rec.idem_key);
			}
		}
	}

	rr_segment_reader_close(r);
	return st;
}

/* Open the index of a sealed file. A missing or damaged index is rebuilt from the whole segment:
 * the probe hides entries that replay has not reached, and a cut here would stay on disk. */
static rr_status_t sealed_index(rr_server_group_t *g, const rr_topic_def_t *def, const char *dir,
                                uint32_t part, uint64_t base, uint64_t first, rr_idindex_t **out)
{
	struct rr_server *srv = g->srv;
	const uint8_t *kek = def->encrypted ? srv->kek : NULL;
	char seg_path[TOPIC_PATH_MAX];
	char idx_path[TOPIC_PATH_MAX];
	rr_status_t st = rr_idindex_path(dir, part, base, idx_path, sizeof(idx_path));

	if (st == RR_OK) {
		st = rr_idindex_open(idx_path, kek, out);
	}

	if (st == RR_OK) {
		st = rr_idindex_verify(*out);

		if (st != RR_OK) {
			rr_idindex_close(*out);
			*out = NULL;
		}
	}

	if (st == RR_OK &&
	    (rr_idindex_partition(*out) != part || rr_idindex_base_offset(*out) != base)) {
		rr_idindex_close(*out);
		*out = NULL;
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK || st == RR_ERR_NOMEM) {
		return st;
	}

	if (st != RR_ERR_NOT_FOUND) {
		RR_LOG_WARN("an id index is damaged and is made again, status %d (topic_id = %u, "
		            "partition = %u, base offset = %llu)",
		            (int) st, (unsigned) def->topic_id, (unsigned) part, (unsigned long long) base);
	}

	collected_t c = {0};

	st = rr_segment_file_path(dir, part, base, seg_path, sizeof(seg_path));

	if (st == RR_OK) {
		st = scan_file(seg_path, kek, first, UINT64_MAX, collect_one, &c);
	}

	if (st == RR_OK) {
		st = rr_server_write_id_index(g, def, part, base, c.list, c.count, out);
	}

	rr_free(c.list);
	return st;
}

rr_status_t rr_server_collect_ids(const char *path, const uint8_t *kek, rr_idindex_entry_t **list,
                                  size_t *n)
{
	collected_t c = {0};
	rr_status_t st = scan_file(path, kek, 0, UINT64_MAX, collect_one, &c);

	if (st != RR_OK) {
		rr_free(c.list);
		c.list = NULL;
		c.count = 0;
	}

	*list = c.list;
	*n = c.count;
	return st;
}

rr_status_t rr_server_scan_ids(void *ctx, const rr_topic_def_t *def, uint64_t first_seq,
                               uint64_t end_seq, const rr_apply_id_sink_t *sink)
{
	rr_server_group_t *g = ctx;
	struct rr_server *srv = g->srv;
	const uint8_t *kek = def->encrypted ? srv->kek : NULL;
	char dir[TOPIC_PATH_MAX];
	rr_status_t st = rr_server_topic_dir(g, def->name, dir, sizeof(dir));

	for (uint32_t part = 0; st == RR_OK && part < def->partition_count; part++) {
		uint64_t *bases = NULL;
		size_t count = 0;

		st = rr_segment_list(dir, part, &bases, &count);

		for (size_t i = 0; st == RR_OK && i < count; i++) {
			char path[TOPIC_PATH_MAX];

			if (i + 1 < count) {
				rr_idindex_t *ix = NULL;

				st = sealed_index(g, def, dir, part, bases[i], first_seq, &ix);

				if (st == RR_OK && rr_idindex_count(ix) > 0 &&
				    rr_idindex_max_seq(ix) >= first_seq) {
					st = sink->sealed(sink->ctx, ix);
				} else if (st == RR_OK) {
					rr_idindex_close(ix);
				}

				continue;
			}

			st = rr_segment_file_path(dir, part, bases[i], path, sizeof(path));

			if (st == RR_OK) {
				st = scan_file(path, kek, first_seq, end_seq, sink->message, sink->ctx);
			}
		}

		rr_free(bases);
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot read the message ids of a topic, status %d (topic = %s)", (int) st,
		             def->name);
	}

	return st;
}
