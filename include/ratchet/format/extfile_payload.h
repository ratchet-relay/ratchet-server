/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_EXTFILE_PAYLOAD_H
#define RR_EXTFILE_PAYLOAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"

/*
 * The EXT_FILE log entry: one write or one removal of one replicated file of an extension (scope
 * global). The core never reads the bytes. Every node applies the entry in log order, so the nodes
 * converge. The apply step changes the file only when the stored file version is the expected one.
 */

#define RR_EXTFILE_VERSION 1u
#define RR_EXTFILE_HEAD_BYTES 12u
#define RR_EXTFILE_NAME_MAX 64u /* a file name, without a terminating zero */

/* The most bytes of one file. */
#define RR_EXTFILE_MAX_BYTES (4u * 1024u * 1024u)

#define RR_EXTFILE_OP_WRITE 1u
#define RR_EXTFILE_OP_REMOVE 2u

typedef struct rr_extfile_change {
	uint8_t op;                /* RR_EXTFILE_OP_WRITE or RR_EXTFILE_OP_REMOVE */
	uint32_t expected_version; /* 0 for a file that must not exist */
	char ext[64];              /* the extension name, rr_ext_name_valid */
	char name[RR_EXTFILE_NAME_MAX + 1u];
	const uint8_t *data; /* NULL when len is 0. After a decode it points into the input */
	uint32_t len;        /* 0 for a remove */
} rr_extfile_change_t;

/* True for 1 to 64 characters of a-z, 0-9, _, - and ., not starting with a dot. */
bool rr_extfile_name_valid(const char *name);

/*
 * RR_ERR_INVALID for an unknown op, a bad extension or file name, a remove with data, a data
 * pointer that is NULL with a length, or more than RR_EXTFILE_MAX_BYTES.
 */
rr_status_t rr_extfile_change_check(const rr_extfile_change_t *c);

/*
 * The payload, little endian: version (1), op (1), extension name length (1), file name length
 * (1), expected file version (4), data length (4), the extension name, the file name, the data.
 * rr_extfile_change_size is 0 for a bad change.
 */
size_t rr_extfile_change_size(const rr_extfile_change_t *c);
rr_status_t rr_extfile_change_encode(const rr_extfile_change_t *c, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a bad version, op, name, field or length. */
rr_status_t rr_extfile_change_decode(const uint8_t *in, size_t len, rr_extfile_change_t *out);

#endif
