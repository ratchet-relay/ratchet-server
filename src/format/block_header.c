/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/block.h"

#define OFF_STORED_LEN 0
#define OFF_COUNT 4
#define OFF_BASE_OFFSET 8
#define OFF_BASE_SEQ 16
#define OFF_BASE_TS 24
#define OFF_CODEC 32
#define OFF_NONCE 40
#define OFF_TAIL_RESERVED 52

_Static_assert(OFF_NONCE + RR_AEAD_NONCE_BYTES == OFF_TAIL_RESERVED, "nonce position");
_Static_assert(OFF_TAIL_RESERVED + 4 == RR_BLOCK_HEADER_BYTES, "block header layout");

void rr_block_header_encode(const rr_block_header_t *h, uint8_t out[RR_BLOCK_HEADER_BYTES])
{
	memset(out, 0, RR_BLOCK_HEADER_BYTES);
	rr_put_le32(out + OFF_STORED_LEN, h->stored_len);
	rr_put_le32(out + OFF_COUNT, h->record_count);
	rr_put_le64(out + OFF_BASE_OFFSET, h->base_offset);
	rr_put_le64(out + OFF_BASE_SEQ, h->base_seq);
	rr_put_le64(out + OFF_BASE_TS, h->base_ts_us);
	out[OFF_CODEC] = h->codec;
	memcpy(out + OFF_NONCE, h->nonce, RR_AEAD_NONCE_BYTES);
}

static int reserved_zero(const uint8_t *in)
{
	for (size_t i = OFF_CODEC + 1; i < OFF_NONCE; i++) {
		if (in[i] != 0) {
			return 0;
		}
	}

	for (size_t i = OFF_TAIL_RESERVED; i < RR_BLOCK_HEADER_BYTES; i++) {
		if (in[i] != 0) {
			return 0;
		}
	}

	return 1;
}

rr_status_t rr_block_header_decode(const uint8_t in[RR_BLOCK_HEADER_BYTES], rr_block_header_t *h)
{
	uint32_t stored_len = rr_get_le32(in + OFF_STORED_LEN);
	uint32_t count = rr_get_le32(in + OFF_COUNT);

	if (stored_len <= RR_BLOCK_CRC_BYTES || stored_len > RR_BLOCK_MAX_BYTES || count == 0) {
		return RR_ERR_CORRUPT;
	}

	if (in[OFF_CODEC] != RR_BLOCK_CODEC_NONE || !reserved_zero(in)) {
		return RR_ERR_CORRUPT;
	}

	h->stored_len = stored_len;
	h->record_count = count;
	h->base_offset = rr_get_le64(in + OFF_BASE_OFFSET);
	h->base_seq = rr_get_le64(in + OFF_BASE_SEQ);
	h->base_ts_us = rr_get_le64(in + OFF_BASE_TS);
	h->codec = in[OFF_CODEC];
	memcpy(h->nonce, in + OFF_NONCE, RR_AEAD_NONCE_BYTES);
	return RR_OK;
}

size_t rr_block_tail_len(const rr_block_header_t *h, int encrypted)
{
	return (size_t) h->stored_len + (encrypted ? RR_AEAD_TAG_BYTES : 0u);
}
