/* SPDX-License-Identifier: Apache-2.0 */

#include "client_header_internal.h"
#include "ratchet/client/rr_client.h"
#include "ratchet/format/hdrblock.h"

/* The library checked the block when it decoded it: a failure here is a broken block. */
static rrc_status_t header_at(const uint8_t *block, size_t len, size_t index, rrc_header_t *out)
{
	rr_header_t h;

	if (rr_hdrblock_entry_at(block, len, index, &h) != RR_OK) {
		return RRC_ERR_PROTOCOL;
	}

	out->name = h.name;
	out->name_len = h.name_len;
	out->value = h.value;
	out->value_len = h.value_len;
	return RRC_OK;
}

rrc_status_t rrc_message_header(const rrc_message_t *m, size_t index, rrc_header_t *out)
{
	if (m == NULL || out == NULL || index >= m->header_count) {
		return RRC_ERR_ARG;
	}

	const rrci_message_t *full = (const rrci_message_t *) m;

	return header_at(full->headers, full->headers_len, index, out);
}

rrc_status_t rrc_sample_header(const rrc_sample_t *s, size_t index, rrc_header_t *out)
{
	if (s == NULL || out == NULL || index >= s->header_count) {
		return RRC_ERR_ARG;
	}

	const rrci_sample_t *full = (const rrci_sample_t *) s;

	return header_at(full->headers, full->headers_len, index, out);
}
