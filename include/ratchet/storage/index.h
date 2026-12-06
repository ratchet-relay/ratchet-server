/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_INDEX_H
#define RR_INDEX_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/core/types.h"

/* Sparse offset index and time index. An indexer thread builds both behind the writer. */
typedef struct rr_index rr_index_t;

rr_status_t rr_index_open(const char *dir, uint32_t interval_bytes, rr_index_t **out);
rr_status_t rr_index_record(rr_index_t *idx, rr_offset_t offset, rr_timestamp_us_t commit_ts_us,
                            uint64_t file_pos);
/* Returns the file position at or before the offset. Scan forward from there. */
rr_status_t rr_index_find_offset(const rr_index_t *idx, rr_offset_t offset, uint64_t *file_pos);
/* Returns the first offset with commit_ts_us >= ts_us. */
rr_status_t rr_index_find_time(const rr_index_t *idx, rr_timestamp_us_t ts_us, rr_offset_t *offset);
/* Highest offset indexed so far. The writer minus this value is the indexer lag. */
rr_offset_t rr_index_high_water(const rr_index_t *idx);
void rr_index_close(rr_index_t *idx);

#endif
