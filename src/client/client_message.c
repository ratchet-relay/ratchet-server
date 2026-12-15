/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/client/rr_client.h"
#include "ratchet/core/endian.h"
#include "ratchet/format/hdrblock.h"

rrc_status_t rrc_message_header(const rrc_message_t *m, size_t index, rrc_header_t *out)
{
	if (m == NULL || out == NULL || index >= m->header_count) {
		return RRC_ERR_ARG;
	}

	const uint8_t *block = m->headers_;
	size_t len = m->headers_len_;
	size_t pos = RR_HDRBLOCK_MIN_BYTES;

	if (block == NULL || len < pos) {
		return RRC_ERR_PROTOCOL;
	}

	for (size_t i = 0;; i++) {
		if (len - pos < 2u) {
			return RRC_ERR_PROTOCOL;
		}

		size_t name_len = rr_get_le16(block + pos);

		if (len - pos - 2u < name_len + 2u) {
			return RRC_ERR_PROTOCOL;
		}

		const uint8_t *name = block + pos + 2u;
		size_t value_len = rr_get_le16(name + name_len);

		pos += 2u + name_len + 2u;

		if (len - pos < value_len) {
			return RRC_ERR_PROTOCOL;
		}

		if (i == index) {
			out->name = (const char *) name;
			out->name_len = name_len;
			out->value = value_len != 0 ? block + pos : NULL;
			out->value_len = value_len;
			return RRC_OK;
		}

		pos += value_len;
	}
}
