#ifndef RR_SEGMENT_FILES_H
#define RR_SEGMENT_FILES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/status.h"

/*
 * Segment files of a topic folder. A file is p<partition>-<base offset>.rrs. A partition has one
 * file at a time that grows, and a new one starts at the offset where the old one ended.
 */

/* Bytes of a segment file name, with the end mark. */
#define RR_SEGMENT_NAME_BYTES 32u

rr_status_t rr_segment_file_name(uint32_t part, uint64_t base_offset, char *out, size_t cap);

/* dir and name joined. RR_ERR_INVALID when the path does not fit. */
rr_status_t rr_segment_file_path(const char *dir, uint32_t part, uint64_t base_offset, char *out,
                                 size_t cap);

/* True when name is exactly what rr_segment_file_name makes. Fills the partition and the offset. */
bool rr_segment_file_parse(const char *name, uint32_t *part, uint64_t *base_offset);

/*
 * The topic id in the file header of a segment file, read without the key (the id is never
 * encrypted). A symbolic link or another kind of entry is RR_ERR_INVALID. A short file or a bad
 * header is RR_ERR_CORRUPT. RR_ERR_NOT_FOUND when the file is absent.
 */
rr_status_t rr_segment_peek_topic_id(const char *path, uint32_t *topic_id);

/*
 * The base offsets of the segment files of a partition, lowest first. *bases is NULL when there
 * are none. The caller frees it with rr_free. Names that are not segment files are ignored.
 */
rr_status_t rr_segment_list(const char *dir, uint32_t part, uint64_t **bases, size_t *count);

/*
 * Remove the file when it is what a crash leaves while a segment is made: no longer than a file
 * header, and shorter than one or all zero. Such a file holds no message. *dropped tells whether it
 * was removed. The caller makes the folder entry durable.
 */
rr_status_t rr_segment_drop_torn(const char *path, bool *dropped);

/*
 * The topic sequence and the commit time of the first message of a file, read from the header of
 * its first block (a block header is never encrypted). *has is false when the file has no block
 * yet. RR_ERR_CORRUPT for a bad block header. The first message of a block has a delta of 0.
 */
rr_status_t rr_segment_first_block(const char *path, uint64_t *base_seq, uint64_t *base_ts_us,
                                   bool *has);

#endif
