/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/server/snapshot_recv.h"
#include "ratchet/storage/segment.h"
#include "ratchet/storage/segment_files.h"

#define PATH_BYTES 1100u

typedef struct bases {
	uint64_t *v;
	size_t n;
	size_t cap;
	rr_status_t st;
} bases_t;

static rr_status_t collect(const char *name, void *ctx)
{
	bases_t *b = ctx;
	uint64_t base = 0;

	if (!rr_segment_file_parse(name, &base)) {
		return RR_OK;
	}

	if (b->n == b->cap) {
		size_t cap = b->cap == 0 ? 8u : b->cap * 2u;
		uint64_t *grown = rr_realloc(RR_MEM_SNAPSHOT, b->v, cap * sizeof(uint64_t));

		if (grown == NULL) {
			b->st = RR_ERR_NOMEM;

			return RR_ERR_NOMEM;
		}

		b->v = grown;
		b->cap = cap;
	}

	b->v[b->n++] = base;

	return RR_OK;
}

static int compare_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *) a;
	uint64_t y = *(const uint64_t *) b;

	return x < y ? -1 : (x > y ? 1 : 0);
}

/* Read every block of one file: tag and CRC are checked, offsets must follow from base. */
static rr_status_t verify_file(const char *path, uint64_t base, const uint8_t *kek, uint64_t *end)
{
	rr_segment_reader_t *rd = NULL;
	rr_status_t st = rr_segment_reader_open(path, kek, &rd);
	uint64_t next = base;
	bool got = true;

	while (st == RR_OK && got) {
		rr_block_view_t v;

		st = rr_segment_reader_next(rd, &v, &got);

		if (st == RR_OK && got) {
			st = v.hdr.base_offset == next ? RR_OK : RR_ERR_CORRUPT;
			next += v.hdr.record_count;
		}
	}

	rr_segment_reader_close(rd);
	*end = next;

	return st;
}

static rr_status_t verify_partition(const char *topic_dir, const rr_meta_topic_t *t, uint32_t part,
                                    const uint8_t *kek)
{
	char dir[PATH_BYTES];
	char path[PATH_BYTES];
	bases_t b = {0};
	uint64_t end = 0;
	rr_status_t st = rr_segment_part_dir(topic_dir, part, dir, sizeof(dir));

	if (st == RR_OK) {
		st = rr_dir_list(dir, collect, &b);
	}

	if (st == RR_OK && b.st != RR_OK) {
		st = b.st;
	}

	if (st == RR_OK && b.n == 0) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		qsort(b.v, b.n, sizeof(uint64_t), compare_u64);
	}

	for (size_t i = 0; st == RR_OK && i < b.n; i++) {
		if (i > 0 && b.v[i] != end) {
			st = RR_ERR_CORRUPT;
			break;
		}

		st = rr_segment_file_path(topic_dir, part, b.v[i], path, sizeof(path));

		if (st == RR_OK) {
			st = verify_file(path, b.v[i], kek, &end);
		}
	}

	if (st == RR_OK && end != t->next_offsets[part]) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK && t->active_bytes != NULL && t->active_bytes[part] != 0) {
		rr_file_t f;
		uint64_t size = 0;

		st = rr_file_open(path, RR_FILE_READ, &f);

		if (st == RR_OK) {
			st = rr_file_size(&f, &size);
			rr_file_close(&f);
		}

		if (st == RR_OK && size != t->active_bytes[part]) {
			st = RR_ERR_CORRUPT;
		}
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("snapshot verify: partition does not match the checkpoint (topic = %s, "
		             "partition = %u, status %d)",
		             t->name, (unsigned) part, (int) st);
	}

	rr_free(b.v);

	return st;
}

rr_status_t rr_snapshot_verify(const char *dir, const rr_meta_t *meta, const uint8_t *kek)
{
	for (size_t i = 0; i < meta->topic_count; i++) {
		const rr_meta_topic_t *t = &meta->topics[i];
		char topic_dir[PATH_BYTES];

		if (t->encrypted != 0 && kek == NULL) {
			RR_LOG_ERROR("snapshot verify: an encrypted topic needs a KEK (topic = %s)", t->name);

			return RR_ERR_INVALID;
		}

		if (snprintf(topic_dir, sizeof(topic_dir), "%s/topics/%s", dir, t->name) >=
		    (int) sizeof(topic_dir)) {
			return RR_ERR_INVALID;
		}

		for (uint32_t p = 0; p < t->partition_count; p++) {
			rr_status_t st = verify_partition(topic_dir, t, p, t->encrypted != 0 ? kek : NULL);

			if (st != RR_OK) {
				return st;
			}
		}
	}

	return RR_OK;
}
