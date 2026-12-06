/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/hdrblock.h"
#include "ratchet/format/record.h"

static rr_status_t hdr_len(const rr_record_t *r, size_t *len)
{
	if (r->hdr_block == NULL) {
		if (r->hdr_block_len != 0) {
			return RR_ERR_INVALID;
		}

		*len = RR_HDRBLOCK_MIN_BYTES;
		return RR_OK;
	}

	if (rr_hdrblock_parse(r->hdr_block, r->hdr_block_len, len) != RR_OK ||
	    *len != r->hdr_block_len) {
		return RR_ERR_INVALID;
	}

	return RR_OK;
}

rr_status_t rr_record_size(const rr_record_t *r, size_t *out)
{
	if ((r->key == NULL && r->key_len > 0) || (r->value == NULL && r->value_len > 0)) {
		return RR_ERR_INVALID;
	}

	if (r->key_len > RR_MESSAGE_HARD_MAX_BYTES || r->value_len > RR_MESSAGE_HARD_MAX_BYTES ||
	    r->key_len + r->value_len > RR_MESSAGE_HARD_MAX_BYTES) {
		return RR_ERR_INVALID;
	}

	size_t hlen;
	rr_status_t st = hdr_len(r, &hlen);

	if (st != RR_OK) {
		return st;
	}

	*out = RR_RECORD_FIXED_BYTES + hlen + 8u + r->key_len + r->value_len;
	return RR_OK;
}

rr_status_t rr_record_encode(const rr_record_t *r, uint8_t *out, size_t cap, size_t *len)
{
	size_t size;
	rr_status_t st = rr_record_size(r, &size);

	if (st != RR_OK) {
		return st;
	}

	if (size > cap) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, r->offset_delta);
	rr_put_le32(out + 4, r->seq_delta);
	rr_put_le32(out + 8, r->ts_delta_us);
	rr_put_le32(out + 12, r->payload_tag);
	memcpy(out + 16, r->idem_key, RR_IDEM_KEY_BYTES);

	size_t pos = RR_RECORD_FIXED_BYTES;

	if (r->hdr_block == NULL) {
		rr_put_le16(out + pos, 0);
		pos += RR_HDRBLOCK_MIN_BYTES;
	} else {
		memcpy(out + pos, r->hdr_block, r->hdr_block_len);
		pos += r->hdr_block_len;
	}

	rr_put_le32(out + pos, r->key_len);
	rr_put_le32(out + pos + 4, r->value_len);
	pos += 8;

	if (r->key_len > 0) {
		memcpy(out + pos, r->key, r->key_len);
		pos += r->key_len;
	}

	if (r->value_len > 0) {
		memcpy(out + pos, r->value, r->value_len);
		pos += r->value_len;
	}

	*len = pos;
	return RR_OK;
}
