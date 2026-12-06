/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/hdrblock.h"
#include "ratchet/format/record.h"

rr_status_t rr_record_decode(const uint8_t *in, size_t avail, rr_record_t *r, size_t *consumed)
{
	if (avail < RR_RECORD_FIXED_BYTES) {
		return RR_ERR_CORRUPT;
	}

	size_t hlen;

	if (rr_hdrblock_parse(in + RR_RECORD_FIXED_BYTES, avail - RR_RECORD_FIXED_BYTES, &hlen) !=
	    RR_OK) {
		return RR_ERR_CORRUPT;
	}

	size_t pos = RR_RECORD_FIXED_BYTES + hlen;

	if (avail - pos < 8) {
		return RR_ERR_CORRUPT;
	}

	uint32_t key_len = rr_get_le32(in + pos);
	uint32_t value_len = rr_get_le32(in + pos + 4);

	if (key_len > RR_MESSAGE_HARD_MAX_BYTES || value_len > RR_MESSAGE_HARD_MAX_BYTES ||
	    key_len + value_len > RR_MESSAGE_HARD_MAX_BYTES) {
		return RR_ERR_CORRUPT;
	}

	size_t body_pos = pos + 8;

	if (avail - body_pos < (size_t) key_len + value_len) {
		return RR_ERR_CORRUPT;
	}

	r->offset_delta = rr_get_le32(in);
	r->seq_delta = rr_get_le32(in + 4);
	r->ts_delta_us = rr_get_le32(in + 8);
	r->payload_tag = rr_get_le32(in + 12);
	memcpy(r->idem_key, in + 16, RR_IDEM_KEY_BYTES);
	r->hdr_block = in + RR_RECORD_FIXED_BYTES;
	r->hdr_block_len = (uint32_t) hlen;
	r->key = in + body_pos;
	r->key_len = key_len;
	r->value = in + body_pos + key_len;
	r->value_len = value_len;
	*consumed = body_pos + key_len + value_len;
	return RR_OK;
}
