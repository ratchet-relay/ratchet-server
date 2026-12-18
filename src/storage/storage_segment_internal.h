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
#include "ratchet/storage/seqindex.h"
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
	rr_seqindex_entry_t *index; /* the sequence index entries of the blocks so far */
	size_t index_count;
	size_t index_cap;
	bool has_last;
	bool dirty;
	bool broken;
	bool index_lost; /* an entry could not be kept: rr_segment_seqindex_write refuses */
};

#ifdef RR_TEST_HOOKS
/* The status that rr_storage_test_segment_fail set for this block write or fsync, else RR_OK. */
rr_status_t rr_segment_test_fail_now(void);
#endif

rr_status_t rr_segment_alloc(uint32_t block_bytes, rr_segment_t **out);

/* Keep the block at pos as a sequence index entry when the rule of seqindex.h picks it. */
void rr_segment_seqindex_push(rr_segment_t *seg, const rr_block_header_t *h, uint64_t pos);

void rr_segment_seqindex_free(rr_segment_t *seg);

/* The block validator for segment files: message records with increasing sequence and time. */
rr_status_t rr_segment_check_records(rr_block_scan_t *s, const rr_block_header_t *h,
                                     const uint8_t *records, size_t len);

#endif
