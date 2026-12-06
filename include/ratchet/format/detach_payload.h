/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_DETACH_PAYLOAD_H
#define RR_DETACH_PAYLOAD_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/limits.h"
#include "ratchet/core/status.h"

/*
 * The payload of a DETACH log entry, little endian: version (1), reserved (3, zero), topic id (4),
 * first sequence (8), partition count (4), reserved (4, zero), then one offset floor (8) for each
 * partition. The entry cuts the old end of a topic. Every message below first_sequence is gone
 * for every consumer. A node deletes the files of a partition that end at or below its floor, and
 * never the newest file. Files end at different offsets on different nodes, so the floor is an
 * offset and the files that go are decided by each node. The first sequence is the same everywhere.
 */

#define RR_DETACH_PAYLOAD_VERSION 1u
#define RR_DETACH_HEAD_BYTES 24u
#define RR_DETACH_PAYLOAD_MAX_BYTES (RR_DETACH_HEAD_BYTES + 8u * RR_TOPIC_PARTITIONS_MAX)

typedef struct rr_detach {
	uint32_t topic_id;
	uint64_t first_seq; /* at least 1 */
	uint32_t part_count;
	uint64_t floors[RR_TOPIC_PARTITIONS_MAX]; /* part_count values. 0 deletes nothing */
} rr_detach_t;

/* RR_ERR_INVALID for a topic id or first sequence of 0 and a partition count of 0 or too big. */
rr_status_t rr_detach_check(const rr_detach_t *d);

/* out has RR_DETACH_PAYLOAD_MAX_BYTES. RR_ERR_INVALID for a bad entry. */
rr_status_t rr_detach_encode(const rr_detach_t *d, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a bad version, a reserved field, a field or the length. */
rr_status_t rr_detach_decode(const uint8_t *in, size_t len, rr_detach_t *out);

#endif
