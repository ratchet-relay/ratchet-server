/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/mem.h"
#include "storage_segment_internal.h"

struct rr_segment_reader {
	rr_file_t file;
	rr_file_header_t hdr;
	rr_aead_t *aead;
	rr_block_scan_t scan;
};

rr_status_t rr_segment_reader_open(const char *path, const uint8_t *kek, rr_segment_reader_t **out)
{
	if (path == NULL || out == NULL) {
		return RR_ERR_INVALID;
	}

	rr_segment_reader_t *r = RR_NEW(RR_MEM_SEGMENT, rr_segment_reader_t);

	if (r == NULL) {
		return RR_ERR_NOMEM;
	}

	r->file.fd = -1;

	rr_status_t st = rr_file_open(path, RR_FILE_READ, &r->file);

	if (st == RR_OK) {
		st = rr_block_load_header(&r->file, kek, &r->hdr, &r->aead);
	}

	if (st == RR_OK) {
		st = rr_block_scan_init(&r->scan, &r->file, &r->hdr, r->aead, rr_segment_check_records,
		                        RR_MEM_SEGMENT);
	}

	if (st != RR_OK) {
		rr_segment_reader_close(r);
		return st;
	}

	*out = r;
	return RR_OK;
}

rr_status_t rr_segment_reader_next(rr_segment_reader_t *r, rr_block_view_t *out, bool *got)
{
	rr_scan_result_t res;
	rr_block_header_t h;
	const uint8_t *records = NULL;
	size_t records_len = 0;
	rr_status_t st = rr_block_scan_next(&r->scan, &res, &h, &records, &records_len);

	*got = false;

	if (st != RR_OK) {
		return st;
	}

	if (res == RR_SCAN_TORN) {
		return RR_ERR_CORRUPT;
	}

	if (res == RR_SCAN_BLOCK) {
		out->hdr = h;
		out->records = records;
		out->records_len = records_len;
		*got = true;
	}

	return RR_OK;
}

void rr_segment_reader_close(rr_segment_reader_t *r)
{
	if (r == NULL) {
		return;
	}

	rr_block_scan_free(&r->scan);
	rr_file_close(&r->file);
	rr_aead_destroy(r->aead);
	rr_free(r);
}
