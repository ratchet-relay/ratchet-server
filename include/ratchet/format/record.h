/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_RECORD_H
#define RR_RECORD_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/limits.h"
#include "ratchet/core/status.h"

#define RR_IDEM_KEY_BYTES 16u

/*
 * A record, little endian: offset delta, topic sequence delta, commit time delta (4 bytes each),
 * payload tag (4), idempotency key (16), header block, key length (4), value length (4), key,
 * value. Deltas are relative to the block header. The decoded pointers point into the input buffer.
 */
#define RR_RECORD_FIXED_BYTES 32u
#define RR_RECORD_TAG_OFFSET 12u

typedef struct rr_record {
	uint32_t offset_delta;
	uint32_t seq_delta;
	uint32_t ts_delta_us;
	uint32_t payload_tag; /* opaque to the core, 0 means no tag */
	uint8_t idem_key[RR_IDEM_KEY_BYTES];
	const uint8_t *hdr_block; /* encoded header block, or NULL for none */
	uint32_t hdr_block_len;
	const uint8_t *key;
	uint32_t key_len;
	const uint8_t *value;
	uint32_t value_len;
} rr_record_t;

/* Encoded size. RR_ERR_INVALID for a bad header block or a message above the hard maximum. */
rr_status_t rr_record_size(const rr_record_t *r, size_t *out);
rr_status_t rr_record_encode(const rr_record_t *r, uint8_t *out, size_t cap, size_t *len);

/* RR_ERR_CORRUPT when the bytes are not a whole valid record. Checks lengths before it reads. */
rr_status_t rr_record_decode(const uint8_t *in, size_t avail, rr_record_t *r, size_t *consumed);

#endif
