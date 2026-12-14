/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/block.h"
#include "ratchet/format/crc32c.h"

static uint32_t body_crc(const uint8_t *hdr, const uint8_t *records, size_t len)
{
	return rr_crc32c_update(rr_crc32c(hdr, RR_BLOCK_HEADER_BYTES), records, len);
}

rr_status_t rr_block_seal(const rr_block_header_t *h, rr_aead_t *aead, uint8_t *buf,
                          size_t records_len, size_t *total_len)
{
	if (records_len == 0 || records_len > RR_BLOCK_MAX_BYTES - RR_BLOCK_CRC_BYTES) {
		return RR_ERR_INVALID;
	}

	rr_block_header_t hh = *h;
	uint8_t *body = buf + RR_BLOCK_HEADER_BYTES;

	hh.stored_len = (uint32_t) (records_len + RR_BLOCK_CRC_BYTES);
	memset(hh.nonce, 0, sizeof(hh.nonce));

	if (aead != NULL) {
		rr_status_t st = rr_crypto_random(hh.nonce, sizeof(hh.nonce));

		if (st != RR_OK) {
			return st;
		}
	}

	rr_block_header_encode(&hh, buf);
	rr_put_le32(body + records_len, body_crc(buf, body, records_len));

	size_t total = RR_BLOCK_HEADER_BYTES + hh.stored_len;

	if (aead != NULL) {
		rr_status_t st = rr_aead_seal(aead, hh.nonce, buf, RR_BLOCK_HEADER_BYTES, body,
		                              hh.stored_len, body, body + hh.stored_len);

		if (st != RR_OK) {
			return st;
		}

		total += RR_AEAD_TAG_BYTES;
	}

	*total_len = total;
	return RR_OK;
}

rr_status_t rr_block_open(const rr_block_header_t *h,
                          const uint8_t hdr_bytes[RR_BLOCK_HEADER_BYTES], rr_aead_t *aead,
                          uint8_t *body, size_t *records_len)
{
	if (aead != NULL) {
		rr_status_t st = rr_aead_open_auth(aead, h->nonce, hdr_bytes, RR_BLOCK_HEADER_BYTES, body,
		                                   h->stored_len, body + h->stored_len, body);

		if (st != RR_OK) {
			return st;
		}
	}

	size_t len = h->stored_len - RR_BLOCK_CRC_BYTES;

	if (rr_get_le32(body + len) != body_crc(hdr_bytes, body, len)) {
		return RR_ERR_CORRUPT;
	}

	*records_len = len;
	return RR_OK;
}
