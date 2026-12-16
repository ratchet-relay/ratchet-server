/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_IDINDEX_H
#define RR_IDINDEX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/format/record.h"

/*
 * The message id index of one sealed segment: a file that maps each 16-byte message id of the
 * segment to the topic sequence of its message. It is derived data: the segment holds the same
 * ids, so a missing or damaged index is rebuilt and never needed for correctness.
 *
 * Layout (version 1, little endian): the 128-byte file header (type IDINDEX, base offset of the
 * segment, partition in file_id, wrapped data key), 64 bytes of meta (counts, sequence range,
 * sizes, CRC32C), the pages, the fence blob, the Bloom blob. A page holds RR_IDINDEX_PAGE_ENTRIES
 * entries of 24 bytes sorted by id. Every page and blob is stored as nonce (12), data, tag (16). In
 * an encrypted file the data is sealed with AES-256-GCM under the file key, with a random nonce per
 * unit and the kind and position as the additional data. In a file without encryption the nonce is
 * zero and the tag holds the CRC32C of the data. The fence blob holds the first id of each page and
 * the Bloom blob a Bloom filter of all ids. Both are read into memory at open.
 *
 * A find costs a Bloom test, a search of the fences in memory and, when the Bloom filter says
 * maybe, one page read. A handle holds no file descriptor: a page read opens the file and closes
 * it. Owner: one thread per handle.
 */
#define RR_IDINDEX_PAGE_ENTRIES 128u

typedef struct rr_idindex rr_idindex_t;

typedef struct rr_idindex_entry {
	uint8_t id[RR_IDEM_KEY_BYTES];
	uint64_t seq;
} rr_idindex_entry_t;

typedef struct rr_idindex_config {
	const char *path; /* the file is written there, through a temporary file and a rename */
	uint32_t group_id;
	uint32_t topic_id;
	uint32_t partition;
	uint64_t base_offset; /* of the segment that the index belongs to */
	const uint8_t *kek;   /* NULL for no encryption */
} rr_idindex_config_t;

/*
 * Write the index of n entries. The entries are sorted in place. A repeated id is
 * RR_ERR_INVALID. n may be 0. The file is synced before the rename. The caller syncs the folder.
 */
rr_status_t rr_idindex_write(const rr_idindex_config_t *cfg, rr_idindex_entry_t *entries, size_t n);

/*
 * Open an index. RR_ERR_NOT_FOUND when the file is absent. RR_ERR_CORRUPT for a bad header, meta,
 * CRC or tag, and RR_ERR_CRYPTO for a wrong key. A caller that gets an error rebuilds the file.
 */
rr_status_t rr_idindex_open(const char *path, const uint8_t *kek, rr_idindex_t **out);

/* *found tells whether the id is in the index, and *seq is the sequence of its message then. */
rr_status_t rr_idindex_find(rr_idindex_t *ix, const uint8_t *id, uint64_t *seq, bool *found);

/* Read and check every page. RR_ERR_CORRUPT or RR_ERR_CRYPTO for a damaged page. */
rr_status_t rr_idindex_verify(rr_idindex_t *ix);

/* The index file of a segment: the segment file name with the extension .idx. */
rr_status_t rr_idindex_path(const char *dir, uint32_t part, uint64_t base_offset, char *out,
                            size_t cap);

uint64_t rr_idindex_count(const rr_idindex_t *ix);
uint64_t rr_idindex_min_seq(const rr_idindex_t *ix);
uint64_t rr_idindex_max_seq(const rr_idindex_t *ix);
uint32_t rr_idindex_partition(const rr_idindex_t *ix);
uint64_t rr_idindex_base_offset(const rr_idindex_t *ix);

/* The file was renamed to path: later reads open it there. RR_ERR_NOMEM keeps the old path. */
rr_status_t rr_idindex_set_path(rr_idindex_t *ix, const char *path);

void rr_idindex_close(rr_idindex_t *ix);

#endif
