/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_EXT_PAYLOAD_H
#define RR_EXT_PAYLOAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/core/topic_name.h"

/*
 * The extensions that a topic has enabled, and the TOPIC_EXT log entry that changes them. The core
 * knows nothing about what an extension does: a name, one flag and an opaque blob.
 */

#define RR_TOPIC_EXTS_MAX 8u
#define RR_EXT_NAME_BYTES 64u /* a name with its terminating zero */

/* The most blob bytes in one TOPIC_EXT entry. */
#define RR_EXT_BLOB_MAX_BYTES (4u * 1024u * 1024u)

/* Flags of a topic extension. KEEP_BLOB is only in a TOPIC_EXT row. */
#define RR_TOPIC_EXT_APPLY_HOOKS 1u /* the extension has hooks that run on the apply path */
#define RR_TOPIC_EXT_KEEP_BLOB 2u   /* keep the blob that is stored, the row has none */

typedef struct rr_topic_ext {
	char name[RR_EXT_NAME_BYTES]; /* 1 to 63 characters of a-z, 0-9 and _ */
	uint8_t flags;                /* RR_TOPIC_EXT_APPLY_HOOKS or 0 */
	uint32_t blob_version;        /* the extension version that wrote the blob, 0 for none */
} rr_topic_ext_t;

/* True for 1 to 63 characters of a-z, 0-9 and _. */
bool rr_ext_name_valid(const char *name);

/*
 * RR_OK when count is at most RR_TOPIC_EXTS_MAX, every name is valid and none is repeated, and
 * every flag is RR_TOPIC_EXT_APPLY_HOOKS or 0.
 */
rr_status_t rr_topic_exts_check(const rr_topic_ext_t *exts, size_t count);

/*
 * The payload of a TOPIC_EXT log entry, little endian: version (1), row count (1), reserved (2,
 * zero), topic id (4), expected extension version (4), topic name length (4), the topic name, then
 * each row: flags (1), name length (1), reserved (2, zero), blob length (4), the extension name,
 * the blob. The rows are the whole enabled set: an extension that is not in a row is disabled and
 * its blob is deleted. A row with KEEP_BLOB has no blob and keeps the stored one. The entry makes
 * the extension version expected + 1. The apply step changes the topic only when the id still has
 * this name and, in the cluster group, the extension version is the expected one. The data group
 * follows and can skip versions: it takes every entry that makes its version higher.
 */

#define RR_EXT_PAYLOAD_VERSION 1u
#define RR_EXT_HEAD_BYTES 16u
#define RR_EXT_ROW_BYTES 8u

typedef struct rr_ext_row {
	rr_topic_ext_t ext;      /* flags may also hold RR_TOPIC_EXT_KEEP_BLOB */
	const uint8_t *blob;     /* NULL when blob_len is 0. After a decode it points into the input */
	uint32_t blob_len;
} rr_ext_row_t;

typedef struct rr_ext_change {
	uint32_t topic_id;
	uint32_t expected_version; /* above 0 */
	char topic_name[RR_TOPIC_NAME_MAX];
	size_t count; /* 0 to RR_TOPIC_EXTS_MAX rows */
	rr_ext_row_t rows[RR_TOPIC_EXTS_MAX];
} rr_ext_change_t;

/*
 * RR_ERR_INVALID for a topic id or version of 0, a bad topic or extension name, a repeated name, an
 * unknown flag, a blob with KEEP_BLOB, a blob pointer that is NULL with a length, or more than
 * RR_EXT_BLOB_MAX_BYTES blob bytes in all.
 */
rr_status_t rr_ext_change_check(const rr_ext_change_t *c);

/* The bytes that rr_ext_change_encode writes. 0 for a bad change. */
size_t rr_ext_change_size(const rr_ext_change_t *c);

/* out has rr_ext_change_size bytes. RR_ERR_INVALID for a bad change. */
rr_status_t rr_ext_change_encode(const rr_ext_change_t *c, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a bad version, a reserved field, a field or the length. */
rr_status_t rr_ext_change_decode(const uint8_t *in, size_t len, rr_ext_change_t *out);

#endif
