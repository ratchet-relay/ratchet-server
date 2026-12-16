/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/block.h"
#include "ratchet/format/crc32c.h"
#include "ratchet/format/file_header.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/segment_files.h"
#include "ratchet/storage/seqindex.h"

#define ENTRY_BYTES 32u
#define META_BYTES 32u
#define PAYLOAD_OFF (RR_FILE_HEADER_BYTES + META_BYTES)

/* Meta, little endian: count, spacing, segment size, reserved, CRC of the entries, CRC of the meta.
 */
#define M_COUNT 0
#define M_SPACING 4
#define M_SEG_SIZE 8
#define M_ENTRY_CRC 24
#define M_CRC 28

struct rr_seqindex {
	rr_seqindex_entry_t *entries;
	size_t count;
};

rr_status_t rr_seqindex_path(const char *dir, uint32_t part, uint64_t base_offset, char *out,
                             size_t cap)
{
	rr_status_t st = rr_segment_file_path(dir, part, base_offset, out, cap);
	size_t n = st == RR_OK ? strlen(out) : 0;

	if (st != RR_OK || n < 4u || strcmp(out + n - 4u, ".prt") != 0) {
		return st != RR_OK ? st : RR_ERR_INVALID;
	}

	memcpy(out + n - 3u, "sqx", 3u);
	return RR_OK;
}

typedef struct list {
	rr_seqindex_entry_t *items;
	size_t count;
	size_t cap;
} list_t;

static rr_status_t list_push(list_t *l, const rr_block_header_t *h, uint64_t pos)
{
	if (l->count == l->cap) {
		size_t cap = l->cap == 0 ? 256 : l->cap * 2;
		rr_seqindex_entry_t *p = rr_realloc(RR_MEM_INDEX, l->items, cap * sizeof(*p));

		if (p == NULL) {
			return RR_ERR_NOMEM;
		}

		l->items = p;
		l->cap = cap;
	}

	l->items[l->count].base_seq = h->base_seq;
	l->items[l->count].base_ts_us = h->base_ts_us;
	l->items[l->count].base_offset = h->base_offset;
	l->items[l->count].pos = pos;
	l->count++;
	return RR_OK;
}

/* Hop over the blocks by their headers. A block that is not whole ends the walk. */
static rr_status_t collect(const rr_file_t *f, uint64_t size, bool encrypted, list_t *l)
{
	uint64_t pos = RR_FILE_HEADER_BYTES;
	uint64_t last = 0;

	while (size - pos >= RR_BLOCK_HEADER_BYTES) {
		uint8_t raw[RR_BLOCK_HEADER_BYTES];
		rr_block_header_t h;
		size_t n = 0;
		rr_status_t st = rr_file_pread(f, raw, sizeof(raw), pos, &n);

		if (st != RR_OK) {
			return st;
		}

		if (n != sizeof(raw) || rr_block_header_decode(raw, &h) != RR_OK) {
			break;
		}

		uint64_t need = RR_BLOCK_HEADER_BYTES + (uint64_t) rr_block_tail_len(&h, encrypted);

		if (size - pos < need) {
			break;
		}

		if (l->count == 0 || pos - last >= RR_SEQINDEX_SPACING_BYTES) {
			st = list_push(l, &h, pos);

			if (st != RR_OK) {
				return st;
			}

			last = pos;
		}

		pos += need;
	}

	return RR_OK;
}

static void encode(uint8_t *buf, const rr_file_header_t *fh, const rr_seqindex_entry_t *entries,
                   size_t count, uint64_t seg_size)
{
	uint8_t *meta = buf + RR_FILE_HEADER_BYTES;
	uint8_t *body = buf + PAYLOAD_OFF;

	rr_file_header_encode(fh, buf);

	for (size_t i = 0; i < count; i++) {
		rr_put_le64(body + i * ENTRY_BYTES, entries[i].base_seq);
		rr_put_le64(body + i * ENTRY_BYTES + 8, entries[i].base_ts_us);
		rr_put_le64(body + i * ENTRY_BYTES + 16, entries[i].base_offset);
		rr_put_le64(body + i * ENTRY_BYTES + 24, entries[i].pos);
	}

	memset(meta, 0, META_BYTES);
	rr_put_le32(meta + M_COUNT, (uint32_t) count);
	rr_put_le32(meta + M_SPACING, RR_SEQINDEX_SPACING_BYTES);
	rr_put_le64(meta + M_SEG_SIZE, seg_size);
	rr_put_le32(meta + M_ENTRY_CRC, rr_crc32c(body, count * ENTRY_BYTES));
	rr_put_le32(meta + M_CRC, rr_crc32c(meta, M_CRC));
}

static rr_status_t write_file(const char *path, const uint8_t *buf, size_t len)
{
	char tmp[1024];
	rr_file_t f = {.fd = -1};
	int n = snprintf(tmp, sizeof(tmp), "%s.tmp", path);

	if (n < 0 || (size_t) n >= sizeof(tmp)) {
		return RR_ERR_INVALID;
	}

	(void) rr_file_unlink(tmp);

	rr_status_t st = rr_file_open(tmp, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f);

	if (st == RR_OK) {
		st = rr_file_pwrite(&f, buf, len, 0);
	}

	if (st == RR_OK) {
		st = rr_file_sync(&f);
	}

	if (f.fd >= 0) {
		rr_file_close(&f);
	}

	if (st == RR_OK) {
		st = rr_file_rename(tmp, path);
	}

	if (st != RR_OK) {
		(void) rr_file_unlink(tmp);
	}

	return st;
}

rr_status_t rr_seqindex_build(const char *seg_path, const char *idx_path)
{
	if (seg_path == NULL || idx_path == NULL) {
		return RR_ERR_INVALID;
	}

	uint8_t raw[RR_FILE_HEADER_BYTES];
	rr_file_header_t seg_hdr;
	rr_file_t f = {.fd = -1};
	list_t l = {0};
	uint64_t size = 0;
	size_t n = 0;
	rr_status_t st = rr_file_open(seg_path, RR_FILE_READ, &f);

	if (st == RR_OK) {
		st = rr_file_size(&f, &size);
	}

	if (st == RR_OK) {
		st = rr_file_pread(&f, raw, sizeof(raw), 0, &n);
	}

	if (st == RR_OK && n != sizeof(raw)) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		st = rr_file_header_decode(raw, &seg_hdr);
	}

	if (st == RR_OK && seg_hdr.type != RR_FILE_TYPE_SEGMENT) {
		st = RR_ERR_INVALID;
	}

	if (st == RR_OK) {
		st = collect(&f, size, (seg_hdr.flags & RR_FILE_FLAG_ENCRYPTED) != 0, &l);
	}

	if (st == RR_OK) {
		st = rr_seqindex_write(idx_path, &seg_hdr, l.items, l.count, size);
	}

	rr_file_close(&f);
	rr_free(l.items);
	return st;
}

rr_status_t rr_seqindex_write(const char *idx_path, const rr_file_header_t *seg_hdr,
                              const rr_seqindex_entry_t *entries, size_t count, uint64_t seg_size)
{
	if (idx_path == NULL || seg_hdr == NULL || (count > 0 && entries == NULL) ||
	    count > UINT32_MAX) {
		return RR_ERR_INVALID;
	}

	rr_file_header_t fh = {0};
	size_t len = PAYLOAD_OFF + count * ENTRY_BYTES;
	uint8_t *buf = rr_alloc(RR_MEM_INDEX, len);

	if (buf == NULL) {
		return RR_ERR_NOMEM;
	}

	fh.type = RR_FILE_TYPE_SEQINDEX;
	fh.group_id = seg_hdr->group_id;
	fh.file_id = seg_hdr->file_id;
	fh.base_offset = seg_hdr->base_offset;
	fh.partition_map_version = seg_hdr->partition_map_version;
	fh.topic_id = seg_hdr->topic_id;
	encode(buf, &fh, entries, count, seg_size);

	rr_status_t st = write_file(idx_path, buf, len);

	rr_free(buf);
	return st;
}

static rr_status_t decode_entries(rr_seqindex_t *ix, const uint8_t *body, size_t count,
                                  uint64_t seg_size)
{
	for (size_t i = 0; i < count; i++) {
		rr_seqindex_entry_t *e = &ix->entries[i];

		e->base_seq = rr_get_le64(body + i * ENTRY_BYTES);
		e->base_ts_us = rr_get_le64(body + i * ENTRY_BYTES + 8);
		e->base_offset = rr_get_le64(body + i * ENTRY_BYTES + 16);
		e->pos = rr_get_le64(body + i * ENTRY_BYTES + 24);

		if (e->pos < RR_FILE_HEADER_BYTES || e->pos >= seg_size) {
			return RR_ERR_CORRUPT;
		}

		if (i > 0 && (e->pos <= e[-1].pos || e->base_seq <= e[-1].base_seq ||
		              e->base_ts_us < e[-1].base_ts_us || e->base_offset <= e[-1].base_offset)) {
			return RR_ERR_CORRUPT;
		}
	}

	return RR_OK;
}

rr_status_t rr_seqindex_open(const char *path, uint32_t part, uint64_t base_offset,
                             uint64_t seg_size, rr_seqindex_t **out)
{
	if (path == NULL || out == NULL) {
		return RR_ERR_INVALID;
	}

	rr_file_t f = {.fd = -1};
	rr_file_header_t fh;
	uint8_t head[PAYLOAD_OFF];
	uint8_t *body = NULL;
	rr_seqindex_t *ix = NULL;
	uint64_t size = 0;
	size_t n = 0;
	rr_status_t st = rr_file_open(path, RR_FILE_READ, &f);

	if (st == RR_OK) {
		st = rr_file_size(&f, &size);
	}

	if (st == RR_OK && size < PAYLOAD_OFF) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		st = rr_file_pread(&f, head, sizeof(head), 0, &n);
	}

	if (st == RR_OK && n != sizeof(head)) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		st = rr_file_header_decode(head, &fh);
	}

	const uint8_t *meta = head + RR_FILE_HEADER_BYTES;
	uint64_t count = 0;

	if (st == RR_OK) {
		count = rr_get_le32(meta + M_COUNT);

		if (fh.type != RR_FILE_TYPE_SEQINDEX || fh.file_id != part ||
		    fh.base_offset != base_offset || rr_get_le32(meta + M_CRC) != rr_crc32c(meta, M_CRC) ||
		    rr_get_le64(meta + M_SEG_SIZE) != seg_size ||
		    size != PAYLOAD_OFF + count * ENTRY_BYTES) {
			st = RR_ERR_CORRUPT;
		}
	}

	if (st == RR_OK) {
		ix = RR_NEW(RR_MEM_INDEX, rr_seqindex_t);
		body = rr_alloc(RR_MEM_INDEX, count * ENTRY_BYTES + 1u);

		if (ix != NULL) {
			ix->entries = rr_alloc(RR_MEM_INDEX, count * sizeof(*ix->entries) + 1u);
			ix->count = count;
		}

		if (ix == NULL || body == NULL || ix->entries == NULL) {
			st = RR_ERR_NOMEM;
		}
	}

	if (st == RR_OK && count > 0) {
		st = rr_file_pread(&f, body, count * ENTRY_BYTES, PAYLOAD_OFF, &n);

		if (st == RR_OK && n != count * ENTRY_BYTES) {
			st = RR_ERR_CORRUPT;
		}
	}

	if (st == RR_OK && rr_get_le32(meta + M_ENTRY_CRC) != rr_crc32c(body, count * ENTRY_BYTES)) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		st = decode_entries(ix, body, count, seg_size);
	}

	rr_file_close(&f);
	rr_free(body);

	if (st != RR_OK) {
		rr_seqindex_close(ix);
		return st;
	}

	*out = ix;
	return RR_OK;
}

size_t rr_seqindex_count(const rr_seqindex_t *ix)
{
	return ix->count;
}

bool rr_seqindex_find_seq(const rr_seqindex_t *ix, uint64_t seq, rr_seqindex_entry_t *out)
{
	if (ix->count == 0) {
		return false;
	}

	size_t lo = 0;
	size_t hi = ix->count;

	/* Entries before lo are at or below seq (lo itself counts), entries from hi on are above. */
	while (lo + 1 < hi) {
		size_t mid = lo + (hi - lo) / 2u;

		if (ix->entries[mid].base_seq <= seq) {
			lo = mid;
		} else {
			hi = mid;
		}
	}

	*out = ix->entries[lo];
	return true;
}

bool rr_seqindex_find_time(const rr_seqindex_t *ix, uint64_t ts_us, rr_seqindex_entry_t *out)
{
	if (ix->count == 0 || ix->entries[0].base_ts_us >= ts_us) {
		return false;
	}

	size_t lo = 0;
	size_t hi = ix->count;

	while (lo + 1 < hi) {
		size_t mid = lo + (hi - lo) / 2u;

		if (ix->entries[mid].base_ts_us < ts_us) {
			lo = mid;
		} else {
			hi = mid;
		}
	}

	*out = ix->entries[lo];
	return true;
}

void rr_seqindex_close(rr_seqindex_t *ix)
{
	if (ix == NULL) {
		return;
	}

	rr_free(ix->entries);
	rr_free(ix);
}
