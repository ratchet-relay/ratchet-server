/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_STORAGE_SCAN_INTERNAL_H
#define RR_STORAGE_SCAN_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/format/block.h"
#include "ratchet/format/file_header.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/segment.h"

/* A larger read buffer is freed before the next block. A full default block with its tag fits. */
#define RR_SCAN_BUF_KEEP_BYTES (RR_SEGMENT_BLOCK_DEFAULT_BYTES + RR_AEAD_TAG_BYTES)

typedef enum rr_scan_result { RR_SCAN_BLOCK, RR_SCAN_END, RR_SCAN_TORN } rr_scan_result_t;

typedef struct rr_block_scan rr_block_scan_t;

/*
 * Checks the records of a block that passed its tag and CRC. It may update last_seq, last_ts and
 * has_last (a segment keeps the topic sequence and time there, the log keeps the term).
 * RR_ERR_CORRUPT means the block is damaged.
 */
typedef rr_status_t (*rr_scan_validate_fn)(rr_block_scan_t *s, const rr_block_header_t *h,
                                           const uint8_t *records, size_t len);

/* Walks the blocks of a file and checks every one. Owner: the caller's thread. */
struct rr_block_scan {
	const rr_file_t *file;
	const rr_file_header_t *hdr;
	rr_aead_t *aead;
	rr_scan_validate_fn validate;
	rr_mem_tag_t tag;
	uint64_t file_size;
	uint64_t pos;
	uint64_t next_offset; /* base_offset of the next block: each block advances it by its count */
	uint64_t last_seq;
	uint64_t last_ts;
	bool has_last;
	bool zero_tail; /* the file is preallocated: zero bytes after the last block are the end */
	bool past_end;  /* the torn block has a valid header whose length passes the end of the file */
	uint8_t *buf;
	size_t buf_cap;
};

rr_status_t rr_block_scan_init(rr_block_scan_t *s, const rr_file_t *file,
                               const rr_file_header_t *hdr, rr_aead_t *aead,
                               rr_scan_validate_fn validate, rr_mem_tag_t tag);
void rr_block_scan_free(rr_block_scan_t *s);

/* *zero is true when every byte in from..to is zero. A file that ends early counts as zero. */
rr_status_t rr_storage_range_zero(const rr_file_t *file, uint64_t from, uint64_t to,
                                  rr_mem_tag_t tag, bool *zero);

/* Write zeros over every non-zero byte in from..to. The caller syncs the file. */
rr_status_t rr_storage_zero_fill(const rr_file_t *file, uint64_t from, uint64_t to,
                                 rr_mem_tag_t tag);

/*
 * RR_SCAN_TORN: the file ends inside a block, or the last block fails its check. The scan position
 * stays at the start of that block. Damage with data after it returns RR_ERR_CORRUPT.
 * With zero_tail set, a zero block header gives RR_SCAN_END, and a damaged block with only zeros
 * after it is torn, unless the next block lies whole inside it: then its length is wrong, and that
 * is damage. Only a failed CRC or tag is damage: an OpenSSL failure returns as an error.
 * A block whose length passes the end of the file is torn with past_end set: the scan cannot tell
 * where that block ends, so the caller decides whether data after its header is damage.
 * *records is valid until the next call, whatever that call returns.
 */
rr_status_t rr_block_scan_next(rr_block_scan_t *s, rr_scan_result_t *res, rr_block_header_t *h,
                               const uint8_t **records, size_t *records_len);

/* Read the file header and unwrap the data key into a new AEAD. aead is NULL when unencrypted. */
rr_status_t rr_block_load_header(const rr_file_t *file, const uint8_t *kek, rr_file_header_t *hdr,
                                 rr_aead_t **aead);

#endif
