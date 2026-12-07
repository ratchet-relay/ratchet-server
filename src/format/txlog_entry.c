/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/txlog_entry.h"

size_t rr_txlog_entry_body_len(const rr_txlog_entry_t *e)
{
	return RR_TXLOG_ENTRY_FIXED_BYTES + (size_t) e->payload_len;
}

void rr_txlog_entry_encode(const rr_txlog_entry_t *e, uint8_t *out)
{
	out[0] = e->kind;
	out[1] = 0;
	rr_put_le16(out + 2, 0);
	rr_put_le32(out + 4, e->group_id);

	if (e->payload_len > 0) {
		memcpy(out + RR_TXLOG_ENTRY_FIXED_BYTES, e->payload, e->payload_len);
	}
}

rr_status_t rr_txlog_entry_decode(const uint8_t *body, size_t len, rr_txlog_entry_t *e)
{
	if (len < RR_TXLOG_ENTRY_FIXED_BYTES ||
	    len - RR_TXLOG_ENTRY_FIXED_BYTES > RR_TXLOG_ENTRY_MAX_BYTES) {
		return RR_ERR_CORRUPT;
	}

	if (body[0] < RR_TXLOG_NOOP || body[0] > RR_TXLOG_FOUNDING_LIST || body[1] != 0 ||
	    rr_get_le16(body + 2) != 0) {
		return RR_ERR_CORRUPT;
	}

	e->kind = body[0];
	e->group_id = rr_get_le32(body + 4);
	e->payload = body + RR_TXLOG_ENTRY_FIXED_BYTES;
	e->payload_len = (uint32_t) (len - RR_TXLOG_ENTRY_FIXED_BYTES);
	return RR_OK;
}
