/* SPDX-License-Identifier: Apache-2.0 */

#include <stdbool.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/crc32c.h"
#include "ratchet/format/file_header.h"

/* Little-endian layout. Bytes 92 to 95 and 104 to 123 are reserved and zero. */
#define OFF_MAGIC 0
#define OFF_VERSION 4
#define OFF_TYPE 6
#define OFF_FLAGS 7
#define OFF_GROUP 8
#define OFF_FILE_ID 12
#define OFF_BASE_OFFSET 16
#define OFF_PMV 24
#define OFF_TOPIC 28
#define OFF_DEK 32
#define OFF_BASE_TERM 96
#define OFF_CRC 124

/* "RRF1" as bytes. */
#define FILE_MAGIC 0x31465252u

_Static_assert(OFF_DEK + RR_WRAPPED_KEY_BYTES <= OFF_CRC, "wrapped key overlaps the CRC");
_Static_assert(OFF_DEK + RR_WRAPPED_KEY_BYTES <= OFF_BASE_TERM, "wrapped key overlaps the term");
_Static_assert(OFF_CRC + 4 == RR_FILE_HEADER_BYTES, "CRC must end the header");

void rr_file_header_encode(const rr_file_header_t *h, uint8_t out[RR_FILE_HEADER_BYTES])
{
	memset(out, 0, RR_FILE_HEADER_BYTES);
	rr_put_le32(out + OFF_MAGIC, FILE_MAGIC);
	rr_put_le16(out + OFF_VERSION, RR_FILE_VERSION);
	out[OFF_TYPE] = h->type;
	out[OFF_FLAGS] = h->flags;
	rr_put_le32(out + OFF_GROUP, h->group_id);
	rr_put_le32(out + OFF_FILE_ID, h->file_id);
	rr_put_le64(out + OFF_BASE_OFFSET, h->base_offset);
	rr_put_le32(out + OFF_PMV, h->partition_map_version);
	rr_put_le32(out + OFF_TOPIC, h->topic_id);
	memcpy(out + OFF_DEK, h->wrapped_dek, RR_WRAPPED_KEY_BYTES);

	if (h->type == RR_FILE_TYPE_TXLOG) {
		rr_put_le64(out + OFF_BASE_TERM, h->base_term);
	}

	rr_put_le32(out + OFF_CRC, rr_crc32c(out, OFF_CRC));
}

rr_status_t rr_file_header_decode(const uint8_t in[RR_FILE_HEADER_BYTES], rr_file_header_t *h)
{
	if (rr_get_le32(in + OFF_MAGIC) != FILE_MAGIC) {
		return RR_ERR_CORRUPT;
	}

	if (rr_get_le32(in + OFF_CRC) != rr_crc32c(in, OFF_CRC)) {
		return RR_ERR_CORRUPT;
	}

	if (rr_get_le16(in + OFF_VERSION) != RR_FILE_VERSION) {
		return RR_ERR_INVALID;
	}

	if ((in[OFF_TYPE] != RR_FILE_TYPE_SEGMENT && in[OFF_TYPE] != RR_FILE_TYPE_TXLOG &&
	     in[OFF_TYPE] != RR_FILE_TYPE_IDINDEX && in[OFF_TYPE] != RR_FILE_TYPE_SEQINDEX) ||
	    (in[OFF_FLAGS] & ~RR_FILE_FLAG_ENCRYPTED) != 0) {
		return RR_ERR_CORRUPT;
	}

	for (size_t i = OFF_DEK + RR_WRAPPED_KEY_BYTES; i < OFF_CRC; i++) {
		bool term_byte =
		    in[OFF_TYPE] == RR_FILE_TYPE_TXLOG && i >= OFF_BASE_TERM && i < OFF_BASE_TERM + 8u;

		if (!term_byte && in[i] != 0) {
			return RR_ERR_CORRUPT;
		}
	}

	h->type = in[OFF_TYPE];
	h->flags = in[OFF_FLAGS];
	h->group_id = rr_get_le32(in + OFF_GROUP);
	h->file_id = rr_get_le32(in + OFF_FILE_ID);
	h->base_offset = rr_get_le64(in + OFF_BASE_OFFSET);
	h->partition_map_version = rr_get_le32(in + OFF_PMV);
	h->topic_id = rr_get_le32(in + OFF_TOPIC);
	memcpy(h->wrapped_dek, in + OFF_DEK, RR_WRAPPED_KEY_BYTES);
	h->base_term = rr_get_le64(in + OFF_BASE_TERM);
	return RR_OK;
}
