/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_TOPIC_READER_H
#define RR_TOPIC_READER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/core/types.h"
#include "ratchet/format/record.h"

/*
 * Reads one topic as a single stream in topic sequence order. It merges the segments of all
 * partitions. It opens the files read-only, so it may run on a thread other than the writer.
 * Owner: one thread per reader.
 *
 * The caller gives a limit with each read: the next topic sequence the apply step will assign. The
 * apply step writes a message before it moves that number, so every sequence below the limit is
 * complete in its file. The reader never returns a sequence at or above the limit and treats a
 * partly written block at the end of a file as not there yet. Damage anywhere else returns
 * RR_ERR_CORRUPT.
 *
 * A partition is a list of segment files (storage/segment_files.h). The reader starts at the oldest
 * file and goes on to the file that starts where the last one ended, once that file exists. A
 * rolled file is final before the next one is made.
 *
 * Opening at a sequence picks the file that can hold it (rr_segment_find). In a sealed file with a
 * sequence index (storage/seqindex.h) the scan starts at the block that the index names. The newest
 * file has no index and is scanned from its first block.
 */
typedef struct rr_topic_reader rr_topic_reader_t;

typedef struct rr_topic_msg {
	uint32_t partition;
	rr_offset_t offset;
	uint64_t topic_seq;
	rr_timestamp_us_t commit_ts_us;
	uint32_t payload_tag;
	uint8_t idem_key[RR_IDEM_KEY_BYTES];
	const uint8_t *hdr_block; /* encoded header block, or NULL for none */
	uint32_t hdr_block_len;
	const uint8_t *key;
	uint32_t key_len;
	const uint8_t *value;
	uint32_t value_len;
} rr_topic_msg_t;

/*
 * dir is the topic folder and count the number of partitions. kek is NULL for an unencrypted topic
 * and is copied. The first message returned has a sequence of at least from_seq.
 * RR_ERR_NOT_FOUND when a partition has no file. A wrong KEK returns RR_ERR_CRYPTO.
 */
rr_status_t rr_topic_reader_open(const char *dir, uint32_t count, const uint8_t *kek,
                                 uint64_t from_seq, rr_topic_reader_t **out);

/*
 * The next message below limit_seq. *got is false when none is ready: call again after the limit
 * grows. The pointers in out stay valid until the next call on this reader.
 */
rr_status_t rr_topic_reader_next(rr_topic_reader_t *r, uint64_t limit_seq, rr_topic_msg_t *out,
                                 bool *got);

/*
 * Like rr_topic_reader_next, but the message stays: the next peek or next returns it again. Its
 * pointers stay valid until a call that follows a next.
 */
rr_status_t rr_topic_reader_peek(rr_topic_reader_t *r, uint64_t limit_seq, rr_topic_msg_t *out,
                                 bool *got);

void rr_topic_reader_close(rr_topic_reader_t *r);

#endif
