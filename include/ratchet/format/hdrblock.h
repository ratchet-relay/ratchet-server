/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_HDRBLOCK_H
#define RR_HDRBLOCK_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"

/*
 * A header block is a 2-byte count, then per header: name length (2), name, value length (2),
 * value. Names are 1 to 32 bytes of [A-Za-z0-9._-]. The broker keeps names that start with "rr."
 * in any case of the letters. A client may not repeat a name, compared without case: write names
 * in lower case.
 */

#define RR_HDR_NAME_MAX 32u
#define RR_HDR_VALUE_MAX 512u
#define RR_HDR_CLIENT_COUNT_MAX 8u
#define RR_HDR_BROKER_PREFIX "rr."
#define RR_HDR_CLIENT_BYTES_MAX                                                                    \
	(RR_HDR_CLIENT_COUNT_MAX * (2u + RR_HDR_NAME_MAX + 2u + RR_HDR_VALUE_MAX))
#define RR_HDR_RESERVE_BYTES 1024u
#define RR_HDR_ENTRIES_MAX_BYTES (RR_HDR_CLIENT_BYTES_MAX + RR_HDR_RESERVE_BYTES)
#define RR_HDRBLOCK_MIN_BYTES 2u
#define RR_HDRBLOCK_MAX_BYTES (RR_HDRBLOCK_MIN_BYTES + RR_HDR_ENTRIES_MAX_BYTES)

_Static_assert(RR_HDR_CLIENT_BYTES_MAX == 4384u, "client header bytes");
_Static_assert(RR_HDR_ENTRIES_MAX_BYTES == 5408u, "header block hard cap");

typedef struct rr_header {
	const char *name;
	uint16_t name_len;
	const uint8_t *value;
	uint16_t value_len;
} rr_header_t;

/* RR_ERR_INVALID for a bad name, a long value, or a block above the hard cap. */
rr_status_t rr_hdrblock_encode(const rr_header_t *hdrs, size_t count, uint8_t *out, size_t cap,
                               size_t *len);

/* Check the structure and the caps. *len is the block size. RR_ERR_CORRUPT on any violation. */
rr_status_t rr_hdrblock_parse(const uint8_t *in, size_t avail, size_t *len);

/*
 * The rules for a block that a client sends. *count is its number of headers. RR_ERR_LIMIT above
 * RR_HDR_CLIENT_COUNT_MAX headers, RR_ERR_DENIED for a name that starts with RR_HDR_BROKER_PREFIX
 * in any case of its letters, RR_ERR_EXISTS for a name that repeats an earlier one without case,
 * RR_ERR_CORRUPT for a cut block. A NULL block has no header. The block must have passed
 * rr_hdrblock_parse first: the compare without case holds only for its name bytes.
 */
rr_status_t rr_hdrblock_client_check(const uint8_t *block, size_t len, size_t *count);

/*
 * Header index of a block, which need not have passed rr_hdrblock_parse: name and value point into
 * the block, value NULL when empty. RR_ERR_INVALID for an index at or past the count of the block,
 * RR_ERR_CORRUPT when the block ends before that header does. It reads no byte past len.
 */
rr_status_t rr_hdrblock_entry_at(const uint8_t *block, size_t len, size_t index, rr_header_t *out);

#endif
