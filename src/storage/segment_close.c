#include "ratchet/core/mem.h"
#include "storage_segment_internal.h"

rr_status_t rr_segment_alloc(uint32_t block_bytes, rr_segment_t **out)
{
	if (block_bytes == 0) {
		block_bytes = RR_SEGMENT_BLOCK_DEFAULT_BYTES;
	}

	if (block_bytes < RR_SEGMENT_BLOCK_MIN_BYTES || block_bytes > RR_BLOCK_MAX_BYTES) {
		return RR_ERR_INVALID;
	}

	rr_segment_t *seg = RR_NEW(RR_MEM_SEGMENT, rr_segment_t);

	if (seg == NULL) {
		return RR_ERR_NOMEM;
	}

	seg->file.fd = -1;
	seg->buf_cap = RR_BLOCK_HEADER_BYTES + (size_t) block_bytes + RR_AEAD_TAG_BYTES;
	seg->rec_cap = block_bytes - RR_BLOCK_CRC_BYTES;
	seg->buf = rr_alloc(RR_MEM_SEGMENT, seg->buf_cap);

	if (seg->buf == NULL) {
		rr_free(seg);
		return RR_ERR_NOMEM;
	}

	*out = seg;
	return RR_OK;
}

void rr_segment_close(rr_segment_t *seg)
{
	if (seg == NULL) {
		return;
	}

	rr_file_close(&seg->file);
	rr_aead_destroy(seg->aead);
	rr_free(seg->buf);
	rr_free(seg);
}

rr_offset_t rr_segment_base_offset(const rr_segment_t *seg)
{
	return seg->hdr.base_offset;
}

uint32_t rr_segment_topic_id(const rr_segment_t *seg)
{
	return seg->hdr.topic_id;
}

rr_offset_t rr_segment_next_offset(const rr_segment_t *seg)
{
	return seg->next_offset;
}

uint64_t rr_segment_size_bytes(const rr_segment_t *seg)
{
	return seg->write_pos;
}
