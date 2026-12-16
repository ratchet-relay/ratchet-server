/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_SEQINDEX_H
#define RR_SEQINDEX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/format/file_header.h"

/*
 * The sequence index of one sealed segment: a sparse list of blocks. Each entry holds the first
 * topic sequence, the first commit time, the offset and the file position of one block. A reader
 * that wants a sequence or a time starts at the last entry before it and does not scan the file
 * from the start. It is derived data and holds no message content, so it is not encrypted. The
 * block headers of the segment hold the same numbers, so a missing or damaged index is built again.
 *
 * Layout (version 1, little endian): the 128-byte file header (type SEQINDEX), 32 bytes of meta
 * (entry count, spacing, size of the segment, CRC32C of the entries, CRC32C of the meta), then the
 * entries of 32 bytes: sequence, time, offset, position.
 *
 * The first block always has an entry. A later block has one when it starts at least
 * RR_SEQINDEX_SPACING_BYTES after the last entry. The size of the segment is stored, and an index
 * whose size differs from the file is refused, so an index never describes a file that grew.
 * Owner: one thread per handle.
 */
#define RR_SEQINDEX_SPACING_BYTES (64u * 1024u)

typedef struct rr_seqindex rr_seqindex_t;

typedef struct rr_seqindex_entry {
	uint64_t base_seq;
	uint64_t base_ts_us;
	uint64_t base_offset;
	uint64_t pos; /* of the block header in the segment file */
} rr_seqindex_entry_t;

/* The index file of a segment: the segment file name with the extension .sqx. */
rr_status_t rr_seqindex_path(const char *dir, uint32_t part, uint64_t base_offset, char *out,
                             size_t cap);

/*
 * Read the block headers of the segment file (never the data) and write its index, through a
 * temporary file and a rename. The file is synced before the rename. The caller syncs the folder.
 * The segment must be sealed: no writer may append to it.
 */
rr_status_t rr_seqindex_build(const char *seg_path, const char *idx_path);

/*
 * Write the index of a segment from entries the caller kept by the rule above, in the same way and
 * with the same bytes as rr_seqindex_build. seg_hdr is the header of the segment and seg_size its
 * size in bytes. The caller syncs the folder.
 */
rr_status_t rr_seqindex_write(const char *idx_path, const rr_file_header_t *seg_hdr,
                              const rr_seqindex_entry_t *entries, size_t count, uint64_t seg_size);

/*
 * Open an index. part, base_offset and seg_size are what the caller knows of the segment: any
 * difference is RR_ERR_CORRUPT. RR_ERR_NOT_FOUND when the file is absent. A caller that gets an
 * error builds the file again or reads without it.
 */
rr_status_t rr_seqindex_open(const char *path, uint32_t part, uint64_t base_offset,
                             uint64_t seg_size, rr_seqindex_t **out);

size_t rr_seqindex_count(const rr_seqindex_t *ix);

/* The last entry with a sequence at or below seq, else the first one. False for no entries. */
bool rr_seqindex_find_seq(const rr_seqindex_t *ix, uint64_t seq, rr_seqindex_entry_t *out);

/*
 * The last entry whose first commit time is below ts_us: no message before that block has a time
 * at or above ts_us. False when no entry has a time below ts_us.
 */
bool rr_seqindex_find_time(const rr_seqindex_t *ix, uint64_t ts_us, rr_seqindex_entry_t *out);

void rr_seqindex_close(rr_seqindex_t *ix);

#endif
