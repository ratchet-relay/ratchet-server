/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/setting_payload.h"

rr_status_t rr_setting_encode(const rr_setting_change_t *c, uint8_t out[RR_SETTING_PAYLOAD_BYTES])
{
	if (c->key == 0) {
		return RR_ERR_INVALID;
	}

	memset(out, 0, RR_SETTING_PAYLOAD_BYTES);
	out[0] = RR_SETTING_PAYLOAD_VERSION;
	rr_put_le16(out + 2, c->key);
	rr_put_le64(out + 4, c->value);
	return RR_OK;
}

rr_status_t rr_setting_decode(const uint8_t *in, size_t len, rr_setting_change_t *out)
{
	if (len != RR_SETTING_PAYLOAD_BYTES || in[0] != RR_SETTING_PAYLOAD_VERSION || in[1] != 0 ||
	    rr_get_le16(in + 2) == 0) {
		return RR_ERR_CORRUPT;
	}

	out->key = rr_get_le16(in + 2);
	out->value = rr_get_le64(in + 4);
	return RR_OK;
}
