/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/storage/index.h"

#include "ratchet/core/macros.h"

rr_status_t rr_index_open(const char *dir, uint32_t interval_bytes, rr_index_t **out)
{
	RR_UNUSED(dir);
	RR_UNUSED(interval_bytes);
	RR_UNUSED(out);
	return RR_ERR_UNIMPL;
}

rr_status_t rr_index_record(rr_index_t *idx, rr_offset_t offset, rr_timestamp_us_t commit_ts_us,
                            uint64_t file_pos)
{
	RR_UNUSED(idx);
	RR_UNUSED(offset);
	RR_UNUSED(commit_ts_us);
	RR_UNUSED(file_pos);
	return RR_ERR_UNIMPL;
}

rr_status_t rr_index_find_offset(const rr_index_t *idx, rr_offset_t offset, uint64_t *file_pos)
{
	RR_UNUSED(idx);
	RR_UNUSED(offset);
	RR_UNUSED(file_pos);
	return RR_ERR_UNIMPL;
}

rr_status_t rr_index_find_time(const rr_index_t *idx, rr_timestamp_us_t ts_us, rr_offset_t *offset)
{
	RR_UNUSED(idx);
	RR_UNUSED(ts_us);
	RR_UNUSED(offset);
	return RR_ERR_UNIMPL;
}

rr_offset_t rr_index_high_water(const rr_index_t *idx)
{
	RR_UNUSED(idx);
	return 0;
}

void rr_index_close(rr_index_t *idx)
{
	RR_UNUSED(idx);
}
