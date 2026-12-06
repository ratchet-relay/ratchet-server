/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_DROP_PAYLOAD_H
#define RR_DROP_PAYLOAD_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/core/topic_name.h"

/*
 * The payload of a TOPIC_DROP log entry, little endian: version (1), reserved (3, zero), topic id
 * (4), name length (4), then the topic name, with no terminator. The apply step drops the topic
 * only when the id still has this name, so a drop never hits a topic that was made later.
 */

#define RR_DROP_PAYLOAD_VERSION 1u
#define RR_DROP_HEAD_BYTES 12u
#define RR_DROP_PAYLOAD_MAX_BYTES (RR_DROP_HEAD_BYTES + RR_TOPIC_NAME_MAX - 1u)

typedef struct rr_drop {
	uint32_t topic_id;
	char name[RR_TOPIC_NAME_MAX];
} rr_drop_t;

/* RR_ERR_INVALID for a topic id of 0 or a name that is not a valid topic name. */
rr_status_t rr_drop_check(const rr_drop_t *d);

/* out has RR_DROP_PAYLOAD_MAX_BYTES. RR_ERR_INVALID for a bad entry. */
rr_status_t rr_drop_encode(const rr_drop_t *d, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a bad version, a reserved field, a field or the length. */
rr_status_t rr_drop_decode(const uint8_t *in, size_t len, rr_drop_t *out);

#endif
