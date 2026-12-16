/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_STORAGE_SEGMENT_INTERNAL_H
#define RR_STORAGE_SEGMENT_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/crypto/crypto.h"
#include "ratchet/format/block.h"
#include "ratchet/format/file_header.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/segment.h"
#include "storage_scan_internal.h"

/* Owner: the writer thread. */
struct rr_segment {
	rr_file_t file;
	rr_file_header_t hdr;
	rr_aead_t *aead;
	size_t rec_cap; /* record bytes of a full block */
	uint64_t write_pos;
	uint64_t writeback_pos; /* rr_segment_writeback started the bytes before it */
	uint64_t next_offset;
	uint64_t last_seq;
	uint64_t last_ts;
	bool has_last;
	bool dirty;
	bool broken;
};

rr_status_t rr_segment_alloc(uint32_t block_bytes, rr_segment_t **out);

/* The block validator for segment files: message records with increasing sequence and time. */
rr_status_t rr_segment_check_records(rr_block_scan_t *s, const rr_block_header_t *h,
                                     const uint8_t *records, size_t len);

#endif
