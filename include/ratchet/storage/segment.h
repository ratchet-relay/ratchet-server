/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_SEGMENT_H
#define RR_SEGMENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/core/types.h"
#include "ratchet/format/block.h"
#include "ratchet/format/hdrblock.h"
#include "ratchet/format/record.h"

/*
 * Append-only partition segment. One writer thread owns each open writer.
 * File layout: a 128-byte file header, then blocks (see format/block.h).
 */
typedef struct rr_segment rr_segment_t;

#define RR_SEGMENT_BLOCK_DEFAULT_BYTES (2u * 1024u * 1024u)
#define RR_SEGMENT_BLOCK_MIN_BYTES 4096u

/* Largest encoded record: the two length fields take 8 bytes. */
#define RR_SEGMENT_RECORD_MAX_BYTES                                                                \
	(RR_RECORD_FIXED_BYTES + RR_HDRBLOCK_MAX_BYTES + 8u + RR_MESSAGE_HARD_MAX_BYTES)

/* Size of the write buffer of rr_segment_append_batch: one block with the largest record. */
#define RR_SEGMENT_BUF_BYTES                                                                       \
	(RR_BLOCK_HEADER_BYTES + RR_SEGMENT_RECORD_MAX_BYTES + RR_BLOCK_CRC_BYTES + RR_AEAD_TAG_BYTES)

_Static_assert(RR_SEGMENT_BLOCK_DEFAULT_BYTES <= RR_SEGMENT_RECORD_MAX_BYTES,
               "the write buffer holds a default block");
_Static_assert(RR_SEGMENT_RECORD_MAX_BYTES + RR_BLOCK_CRC_BYTES <= RR_BLOCK_MAX_BYTES,
               "a block holds the largest record");

typedef struct rr_message_view {
	uint64_t topic_seq;
	rr_timestamp_us_t commit_ts_us;
	uint32_t payload_tag;
	uint8_t idem_key[RR_IDEM_KEY_BYTES];
	const uint8_t *hdr_block; /* encoded header block, or NULL for none */
	uint32_t hdr_block_len;
	const void *key;
	uint32_t key_len;
	const void *value;
	uint32_t value_len;
} rr_message_view_t;

typedef struct rr_segment_config {
	const char *path;
	uint32_t group_id;
	uint32_t segment_id;
	rr_offset_t base_offset;
	uint32_t partition_map_version;
	uint32_t topic_id;    /* stored in the file header, 0 for none */
	uint32_t block_bytes; /* block body (records and CRC) to fill. 0 means the default */
	const uint8_t *kek;   /* RR_KEY_BYTES long. NULL means no encryption */
} rr_segment_config_t;

/*
 * Fails when the file exists. Generates a random data key and stores it wrapped by the KEK. On a
 * failure, RR_ERR_NOSPACE for a full disk among them, no file is left.
 */
rr_status_t rr_segment_create(const rr_segment_config_t *cfg, rr_segment_t **out);

/*
 * Open for append. The kek must be given exactly when the file is encrypted, else RR_ERR_INVALID.
 * A wrong KEK returns RR_ERR_CRYPTO. A torn last block is cut off, unless it starts below
 * synced_next (every message below it was synced before; 0 means unknown): that returns
 * RR_ERR_CORRUPT with no byte changed. Damage before the last block returns RR_ERR_CORRUPT.
 */
rr_status_t rr_segment_open(const char *path, uint32_t block_bytes, const uint8_t *kek,
                            rr_offset_t synced_next, rr_segment_t **out);

/*
 * Append the messages in order. Offsets continue from rr_segment_next_offset. Topic sequences must
 * increase and commit times must not decrease. A batch writes one block per block_bytes and one for
 * the rest. A record above block_bytes gets its own block. On an error the messages before the
 * failing one are in the file. RR_ERR_NOSPACE (a full disk) leaves the segment and its file as they
 * were at the call, so the append can be tried again. After an I/O error the segment is unusable
 * and every later append fails. buf is scratch of RR_SEGMENT_BUF_BYTES: segments of one thread can
 * share it.
 */
rr_status_t rr_segment_append_batch(rr_segment_t *seg, uint8_t *buf, const rr_message_view_t *msgs,
                                    size_t count, rr_offset_t *last_offset);

/* Flush appended data to stable storage. A failure breaks the segment and is RR_ERR_IO. */
rr_status_t rr_segment_sync(rr_segment_t *seg);

/* Start writing the appended bytes to the disk without waiting. A failure breaks the segment. */
rr_status_t rr_segment_writeback(rr_segment_t *seg);

/* Appended bytes that neither rr_segment_writeback nor rr_segment_sync has covered yet. */
uint64_t rr_segment_writeback_pending(const rr_segment_t *seg);

rr_offset_t rr_segment_base_offset(const rr_segment_t *seg);
uint32_t rr_segment_topic_id(const rr_segment_t *seg);
rr_offset_t rr_segment_next_offset(const rr_segment_t *seg);
uint64_t rr_segment_size_bytes(const rr_segment_t *seg);

/*
 * Write the sequence index of the segment (seqindex.h) from the entries kept while its blocks were
 * written or scanned at open, without reading the file. RR_ERR_NOT_FOUND when they are incomplete
 * (an allocation failed or a write broke the segment): rr_seqindex_build reads the file instead.
 * The caller stops appending first and syncs the folder after.
 */
rr_status_t rr_segment_seqindex_write(const rr_segment_t *seg, const char *idx_path);
void rr_segment_close(rr_segment_t *seg);

/* Sequential reader. It is strict: a torn tail returns RR_ERR_CORRUPT. */
typedef struct rr_segment_reader rr_segment_reader_t;

typedef struct rr_block_view {
	rr_block_header_t hdr;
	const uint8_t *records; /* record_count records, valid until the next call */
	size_t records_len;
} rr_block_view_t;

rr_status_t rr_segment_reader_open(const char *path, const uint8_t *kek, rr_segment_reader_t **out);

/* *got is false at the clean end of the file. */
rr_status_t rr_segment_reader_next(rr_segment_reader_t *r, rr_block_view_t *out, bool *got);
void rr_segment_reader_close(rr_segment_reader_t *r);

#endif
