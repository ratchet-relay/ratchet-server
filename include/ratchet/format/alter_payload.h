/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_ALTER_PAYLOAD_H
#define RR_ALTER_PAYLOAD_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/core/topic_name.h"

/*
 * The payload of a TOPIC_ALTER log entry, little endian: version (1), reserved (3, zero), topic id
 * (4), expected settings version (4), field mask (4), max message bytes (4), segment bytes (8),
 * retention in milliseconds (8, 0 keeps for ever), name length (4), then the topic name, with no
 * terminator. A value is read only when its mask bit is set, and every other value is zero. The
 * apply step changes the topic only when the id still has this name and the settings version
 * is the expected one.
 */

#define RR_ALTER_PAYLOAD_VERSION 1u
#define RR_ALTER_HEAD_BYTES 40u
#define RR_ALTER_PAYLOAD_MAX_BYTES (RR_ALTER_HEAD_BYTES + RR_TOPIC_NAME_MAX - 1u)

#define RR_ALTER_RETENTION 1u
#define RR_ALTER_MAX_MESSAGE 2u
#define RR_ALTER_SEGMENT 4u
#define RR_ALTER_MASK_ALL (RR_ALTER_RETENTION | RR_ALTER_MAX_MESSAGE | RR_ALTER_SEGMENT)

typedef struct rr_alter {
	uint32_t topic_id;
	uint32_t expected_version; /* above 0 */
	uint32_t mask;             /* RR_ALTER_* bits, at least one */
	uint32_t max_message_bytes;
	uint64_t segment_bytes;
	uint64_t retention_ms;
	char name[RR_TOPIC_NAME_MAX];
} rr_alter_t;

/*
 * RR_ERR_INVALID for a topic id or version of 0, an empty or unknown mask, a value out of range
 * or set without its bit, or a name that is not a valid topic name.
 */
rr_status_t rr_alter_check(const rr_alter_t *a);

/* out has RR_ALTER_PAYLOAD_MAX_BYTES. RR_ERR_INVALID for a bad entry. */
rr_status_t rr_alter_encode(const rr_alter_t *a, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a bad version, a reserved field, a field or the length. */
rr_status_t rr_alter_decode(const uint8_t *in, size_t len, rr_alter_t *out);

#endif
