/* SPDX-License-Identifier: AGPL-3.0-only */

#include "storage_segment_internal.h"

rr_status_t rr_segment_open(const char *path, uint32_t block_bytes, const uint8_t *kek,
                            rr_offset_t synced_next, rr_segment_t **out)
{
	if (path == NULL || out == NULL) {
		return RR_ERR_INVALID;
	}

	rr_segment_t *seg = NULL;
	rr_block_scan_t scan;
	bool scanning = false;
	rr_scan_result_t res = RR_SCAN_END;
	rr_block_header_t h;
	const uint8_t *records;
	size_t records_len;
	rr_status_t st = rr_segment_alloc(block_bytes, &seg);

	if (st != RR_OK) {
		return st;
	}

	st = rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE, &seg->file);

	if (st == RR_OK) {
		st = rr_block_load_header(&seg->file, kek, &seg->hdr, &seg->aead);
	}

	if (st == RR_OK) {
		st = rr_block_scan_init(&scan, &seg->file, &seg->hdr, seg->aead, rr_segment_check_records,
		                        RR_MEM_SEGMENT);
		scanning = st == RR_OK;
	}

	while (st == RR_OK) {
		uint64_t pos = scan.pos;

		st = rr_block_scan_next(&scan, &res, &h, &records, &records_len);

		if (st == RR_OK && res != RR_SCAN_BLOCK) {
			break;
		}

		if (st == RR_OK) {
			rr_segment_seqindex_push(seg, &h, pos);
		}
	}

	if (st == RR_OK && res == RR_SCAN_TORN && scan.next_offset < synced_next) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK && res == RR_SCAN_TORN) {
		st = rr_file_truncate(&seg->file, scan.pos);
		seg->dirty = true;
	}

	if (st == RR_OK) {
		seg->write_pos = scan.pos;
		seg->writeback_pos = scan.pos;
		seg->next_offset = scan.next_offset;
		seg->last_seq = scan.last_seq;
		seg->last_ts = scan.last_ts;
		seg->has_last = scan.has_last;
		*out = seg;
		seg = NULL;
	}

	if (scanning) {
		rr_block_scan_free(&scan);
	}

	rr_segment_close(seg);
	return st;
}
