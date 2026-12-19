/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/log.h"
#include "ratchet/format/crc32c.h"
#include "ratchet/platform/file.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

#define RECORD_MAX (2u + 0xffffu + 8u + 1u + RR_KEY_BYTES)

static void put_head(const rr_snapshot_t *s, uint8_t out[RR_SNAPSHOT_HEAD_BYTES])
{
	rr_put_le32(out, RR_SNAPSHOT_MAGIC);
	rr_put_le32(out + 4, RR_SNAPSHOT_VERSION);
	rr_put_le64(out + 8, s->index);
	rr_put_le64(out + 16, s->term);
	rr_put_le64(out + 24, s->meta_len);
	rr_put_le32(out + 32, (uint32_t) s->file_count);
	rr_put_le32(out + 36, s->group_id);
	rr_put_le32(out + 40, rr_crc32c(out, 40));
}

static void put_record(const rr_snapshot_t *s, size_t i, uint8_t *out)
{
	const rr_snapshot_file_t *f = &s->files[i];

	out[0] = (uint8_t) (f->name_len & 0xffu);
	out[1] = (uint8_t) (f->name_len >> 8);
	memcpy(out + 2, rr_snapshot_file_name(s, i), f->name_len);
	rr_put_le64(out + 2 + f->name_len, f->length);
	out[10 + f->name_len] = f->flags;

	if ((f->flags & RR_SNAPSHOT_FILE_ENCRYPTED) != 0) {
		memcpy(out + 11 + f->name_len, f->dek, RR_KEY_BYTES);
	}
}

/* The last file whose record starts at or below pos. */
static size_t find_file(const rr_snapshot_t *s, uint64_t pos)
{
	size_t lo = 0;
	size_t hi = s->file_count;

	while (hi - lo > 1) {
		size_t mid = lo + (hi - lo) / 2;

		if (s->files[mid].stream_off <= pos) {
			lo = mid;
		} else {
			hi = mid;
		}
	}

	return lo;
}

static rr_status_t read_data(struct rr_server *srv, const rr_snapshot_t *s, size_t i, uint64_t off,
                             uint8_t *buf, size_t n)
{
	char path[RR_PATH_MAX + 640];
	size_t got = 0;
	rr_file_t f;
	char root[RR_PATH_MAX + RR_TOPIC_NAME_MAX + 48];
	const rr_server_group_t *g = rr_server_group_find(srv, s->group_id);
	bool staged = (s->files[i].flags & RR_SNAPSHOT_FILE_STAGED) != 0;

	if (g == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	const char *rel = rr_snapshot_file_name(s, i);
	size_t rel_len = s->files[i].name_len;
	rr_status_t st = RR_OK;

	if (staged) {
		st = rr_srvsnap_stage_path(g, s->index, root, sizeof(root));
	} else if (g->tomb_count == 0) {
		st = snprintf(root, sizeof(root), "%s", g->topics_dir) >= (int) sizeof(root)
		         ? RR_ERR_INVALID
		         : RR_OK;
	} else {
		/* A dropped topic of the checkpoint may sit in its tombstone folder. */
		const char *slash = memchr(rel, '/', rel_len);

		if (slash == NULL) {
			return RR_ERR_INVALID;
		}

		st = rr_srvtomb_topic_dir(g, rel, (size_t) (slash - rel), root, sizeof(root));
		rel_len -= (size_t) (slash - rel) + 1u;
		rel = slash + 1;
	}

	if (st != RR_OK) {
		return RR_ERR_INVALID;
	}

	int w = snprintf(path, sizeof(path), "%s/%.*s", root, (int) rel_len, rel);

	if (w < 0 || (size_t) w >= sizeof(path)) {
		return RR_ERR_INVALID;
	}

	st = rr_file_open(path, RR_FILE_READ, &f);

	if (st == RR_OK) {
		st = rr_file_pread(&f, buf, n, off, &got);
		rr_file_close(&f);
	}

	if (st != RR_OK || got != n) {
		RR_LOG_ERROR("snapshot: cannot read %zu bytes at %llu of %s, status %d", n,
		             (unsigned long long) off, path, (int) st);

		return st == RR_OK || st == RR_ERR_NOT_FOUND ? RR_ERR_CORRUPT : st;
	}

	return RR_OK;
}

/* Copy from one part of the stream. *got is the byte count, at least 1 when cap is. */
static rr_status_t copy_part(struct rr_server *srv, const rr_snapshot_t *s, uint64_t pos,
                             uint8_t *buf, size_t cap, size_t *got)
{
	uint8_t tmp[RECORD_MAX];
	uint64_t meta_end = RR_SNAPSHOT_HEAD_BYTES + (uint64_t) s->meta_len;
	const uint8_t *src = NULL;
	uint64_t avail = 0;

	if (pos < RR_SNAPSHOT_HEAD_BYTES) {
		put_head(s, tmp);
		src = tmp + pos;
		avail = RR_SNAPSHOT_HEAD_BYTES - pos;
	} else if (pos < meta_end) {
		src = s->meta + (pos - RR_SNAPSHOT_HEAD_BYTES);
		avail = meta_end - pos;
	} else {
		size_t i = find_file(s, pos);
		const rr_snapshot_file_t *f = &s->files[i];
		uint64_t rel = pos - f->stream_off;
		uint64_t rec = rr_srvsnap_record_len(f);

		if (rel >= rec) {
			uint64_t off = rel - rec;
			size_t n = f->length - off < cap ? (size_t) (f->length - off) : cap;

			*got = n;

			return read_data(srv, s, i, off, buf, n);
		}

		put_record(s, i, tmp);
		src = tmp + rel;
		avail = rec - rel;
	}

	*got = avail < cap ? (size_t) avail : cap;
	memcpy(buf, src, *got);

	return RR_OK;
}

rr_status_t rr_snapshot_read(rr_server_t *srv, const rr_snapshot_t *s, uint64_t offset,
                             uint8_t *buf, size_t cap, size_t *len, bool *last)
{
	uint64_t pos = offset;
	size_t n = 0;

	*len = 0;
	*last = false;

	if (offset > s->stream_len) {
		return RR_ERR_INVALID;
	}

	while (n < cap && pos < s->stream_len) {
		size_t got = 0;
		rr_status_t st = copy_part(srv, s, pos, buf + n, cap - n, &got);

		if (st != RR_OK) {
			return st;
		}

		/* A part that gives no byte would loop for ever: the offsets in the manifest are wrong. */
		if (got == 0) {
			RR_LOG_ERROR("snapshot: no byte at stream offset %llu", (unsigned long long) pos);

			return RR_ERR_CORRUPT;
		}

		pos += got;
		n += got;
	}

	*len = n;
	*last = pos == s->stream_len;

	return RR_OK;
}
