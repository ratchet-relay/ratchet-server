/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_SEGMENT_FILES_H
#define RR_SEGMENT_FILES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/storage/seqindex.h"

/*
 * Segment files of a topic folder. A partition has its own folder, <topic folder>/<partition>, and
 * a file in it is <base offset>.prt. A partition has one file at a time that grows, and a new one
 * starts at the offset where the old one ended.
 */

/* Bytes of a segment file name, with the end mark. */
#define RR_SEGMENT_NAME_BYTES 32u

/* Bytes of a path that this module builds, with the end mark. */
#define RR_SEGMENT_DIR_BYTES 1100u

/* The folder of a partition: dir and the partition number in 5 digits, joined. */
rr_status_t rr_segment_part_dir(const char *dir, uint32_t part, char *out, size_t cap);

rr_status_t rr_segment_file_name(uint64_t base_offset, char *out, size_t cap);

/* The path of a segment file in the topic folder dir. RR_ERR_INVALID when it does not fit. */
rr_status_t rr_segment_file_path(const char *dir, uint32_t part, uint64_t base_offset, char *out,
                                 size_t cap);

/* True when name is exactly what rr_segment_file_name makes. Fills the offset. */
bool rr_segment_file_parse(const char *name, uint64_t *base_offset);

/* True when name is the 5 digit name of a partition folder. Fills the partition. */
bool rr_segment_part_parse(const char *name, uint32_t *part);

/*
 * The topic id in the file header of a segment file, read without the key (the id is never
 * encrypted). A symbolic link or another kind of entry is RR_ERR_INVALID. A short file or a bad
 * header is RR_ERR_CORRUPT. RR_ERR_NOT_FOUND when the file is absent.
 */
rr_status_t rr_segment_peek_topic_id(const char *path, uint32_t *topic_id);

/*
 * The base offsets of the segment files of a partition, lowest first. *bases is NULL when there
 * are none, also when the partition folder does not exist. The caller frees it with rr_free. Names
 * that are not segment files are ignored.
 */
rr_status_t rr_segment_list(const char *dir, uint32_t part, uint64_t **bases, size_t *count);

/*
 * Remove the file when it is what a crash leaves while a segment is made: no longer than a file
 * header, and shorter than one or all zero. Such a file holds no message. *dropped tells whether it
 * was removed. The caller makes the folder entry durable. base is the file's first offset: when it
 * is below synced_next (0 means unknown), the file held synced messages, and such a file returns
 * RR_ERR_CORRUPT and stays.
 */
rr_status_t rr_segment_drop_torn(const char *path, uint64_t base, uint64_t synced_next,
                                 bool *dropped);

/*
 * The topic sequence and the commit time of the first message of a file, read from the header of
 * its first block (a block header is never encrypted). *has is false when the file has no block
 * yet. RR_ERR_CORRUPT for a bad block header. The first message of a block has a delta of 0.
 */
rr_status_t rr_segment_first_block(const char *path, uint64_t *base_seq, uint64_t *base_ts_us,
                                   bool *has);

/*
 * The file of a partition that can hold the message with topic sequence seq, or the next one after
 * it: the last file whose first message is at or below seq, else the oldest file. It reads the
 * header of the first block of about log2(files) files. RR_ERR_NOT_FOUND when the partition has no
 * file, or when retention deletes one while it looks (the caller looks again).
 */
rr_status_t rr_segment_find(const char *dir, uint32_t part, uint64_t seq, uint64_t *base);

/*
 * The block of a segment file where a read for sequence seq starts, from the sequence index of the
 * file (storage/seqindex.h). seg_size is the size of the file now. *found is false when the file
 * has no usable index (absent, damaged, or made for a file of another size): the caller reads from
 * the first block then. Only RR_ERR_NOMEM is an error.
 */
rr_status_t rr_segment_seek_entry(const char *dir, uint32_t part, uint64_t base, uint64_t seg_size,
                                  uint64_t seq, rr_seqindex_entry_t *entry, bool *found);

/*
 * A sequence from which a read finds every message of the partition with a commit time at or above
 * ts_us: no such message has a lower sequence. It uses the first block of each file and the
 * sequence index of the chosen file. *has is false when the partition has no message.
 */
rr_status_t rr_segment_time_hint(const char *dir, uint32_t part, uint64_t ts_us, uint64_t *seq,
                                 bool *has);

/*
 * Make the sequence index of every sealed file of the partition that has none (the newest file is
 * not sealed), or whose index does not fit its file. A failure is logged by the caller: the index
 * is only a speed-up.
 */
rr_status_t rr_segment_seal_indexes(const char *dir, uint32_t part, uint32_t *built);

#endif
