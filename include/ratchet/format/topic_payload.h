/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_TOPIC_PAYLOAD_H
#define RR_TOPIC_PAYLOAD_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/limits.h"
#include "ratchet/core/status.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/format/ext_payload.h"

/* The group of every topic that names no other one. It always exists. */
#define RR_GROUP_DEFAULT_ID 1u
#define RR_GROUP_DEFAULT_NAME "default"

/* The cluster group holds membership and cluster-wide settings, no topics. Its name is reserved. */
#define RR_GROUP_CLUSTER_ID 0u
#define RR_GROUP_CLUSTER_NAME "cluster"

/*
 * A topic definition in a log entry, little endian: version (1), flags (1), name length (1),
 * extension count (1, at most RR_TOPIC_EXTS_MAX), topic id (4), partition count (4), max message
 * bytes (4), segment bytes (8), retention in milliseconds (8), group id (4), name bytes, then each
 * enabled extension: flags (1), name length (1), name bytes. Flag bit 0 is encryption. The leader
 * picks the topic id.
 */

#define RR_TOPIC_PAYLOAD_VERSION 1u
#define RR_TOPIC_PAYLOAD_FIXED_BYTES 36u
#define RR_TOPIC_PAYLOAD_MAX_BYTES                                                                 \
	(RR_TOPIC_PAYLOAD_FIXED_BYTES + RR_TOPIC_NAME_MAX - 1u +                                       \
	 RR_TOPIC_EXTS_MAX * (2u + RR_EXT_NAME_BYTES - 1u))
#define RR_TOPIC_FLAG_ENCRYPTED 1u

typedef struct rr_topic_def {
	uint32_t topic_id; /* above 0 */
	uint32_t group_id; /* above 0: the data group that holds the topic */
	uint32_t partition_count;
	uint8_t encrypted; /* 0 or 1 */
	uint32_t max_message_bytes;
	uint64_t segment_bytes; /* above 0 */
	uint64_t retention_ms;  /* 0 keeps for ever */
	/* Not in the payload. The apply step sets 1 at create and adds 1 for each TOPIC_ALTER. */
	uint32_t settings_version;
	/*
	 * The enabled extensions. The create payload holds the names. The apply step sets ext_version
	 * to 1 at create and adds 1 for each TOPIC_EXT entry that changes the set or a blob.
	 */
	uint32_t ext_version;
	uint32_t ext_count;
	rr_topic_ext_t exts[RR_TOPIC_EXTS_MAX];
	char name[RR_TOPIC_NAME_MAX];
} rr_topic_def_t;

/* RR_OK when every field is in range and the name passes rr_topic_name_valid. */
rr_status_t rr_topic_def_check(const rr_topic_def_t *d);

/* RR_ERR_INVALID for a bad definition. out has RR_TOPIC_PAYLOAD_MAX_BYTES. */
rr_status_t rr_topic_payload_encode(const rr_topic_def_t *d, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for any violation: version, flags, reserved byte, a field, name or length. */
rr_status_t rr_topic_payload_decode(const uint8_t *in, size_t len, rr_topic_def_t *out);

/*
 * The payload of a TOPIC_CREATE log entry: length (1) and bytes of the name of a new group, then a
 * topic definition. The length is 0 for a group that exists. A new group takes the group id of the
 * definition. A group name follows the rules of a topic name.
 */
#define RR_TOPIC_CREATE_MAX_BYTES (RR_TOPIC_NAME_MAX + RR_TOPIC_PAYLOAD_MAX_BYTES)

/* new_group is "" for a group that exists. RR_ERR_INVALID for a bad name or definition. */
rr_status_t rr_topic_create_encode(const rr_topic_def_t *d, const char *new_group, uint8_t *out,
                                   size_t *len);

/* RR_ERR_CORRUPT for a bad group name or definition. new_group has RR_TOPIC_NAME_MAX bytes. */
rr_status_t rr_topic_create_decode(const uint8_t *in, size_t len, rr_topic_def_t *out,
                                   char *new_group);

/*
 * The payload of a TOPIC_ATTACH log entry, little endian: settings version (4), extension version
 * (4), both above 0, then a topic definition.
 */
#define RR_TOPIC_ATTACH_HEAD_BYTES 8u
#define RR_TOPIC_ATTACH_MAX_BYTES (RR_TOPIC_ATTACH_HEAD_BYTES + RR_TOPIC_PAYLOAD_MAX_BYTES)

/* RR_ERR_INVALID for a bad definition or version. out has RR_TOPIC_ATTACH_MAX_BYTES. */
rr_status_t rr_topic_attach_encode(const rr_topic_def_t *d, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a version of 0 or a bad topic definition. */
rr_status_t rr_topic_attach_decode(const uint8_t *in, size_t len, rr_topic_def_t *out);

#endif
