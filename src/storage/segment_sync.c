/* SPDX-License-Identifier: AGPL-3.0-only */

#include "storage_segment_internal.h"

rr_status_t rr_segment_sync(rr_segment_t *seg)
{
	if (seg->broken) {
		return RR_ERR_IO;
	}

	if (!seg->dirty) {
		return RR_OK;
	}

	rr_status_t st = rr_file_sync(&seg->file);

#ifdef RR_TEST_HOOKS
	if (st == RR_OK) {
		st = rr_segment_test_fail_now();
	}
#endif

	/* After a failed fsync the kernel may drop the dirty pages, so a later one proves nothing. */
	if (st != RR_OK) {
		seg->broken = true;
		return RR_ERR_IO;
	}

	seg->dirty = false;
	seg->writeback_pos = seg->write_pos;
	return RR_OK;
}

rr_status_t rr_segment_writeback(rr_segment_t *seg)
{
	if (seg->broken) {
		return RR_ERR_IO;
	}

	if (seg->writeback_pos >= seg->write_pos) {
		return RR_OK;
	}

	rr_status_t st =
	    rr_file_writeback(&seg->file, seg->writeback_pos, seg->write_pos - seg->writeback_pos);

	if (st != RR_OK) {
		seg->broken = true;
		return st;
	}

	seg->writeback_pos = seg->write_pos;
	return RR_OK;
}

uint64_t rr_segment_writeback_pending(const rr_segment_t *seg)
{
	return seg->write_pos - seg->writeback_pos;
}
