/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/drop_payload.h"

rr_status_t rr_drop_check(const rr_drop_t *d)
{
	if (d->topic_id == 0 || memchr(d->name, '\0', sizeof(d->name)) == NULL ||
	    !rr_topic_name_valid(d->name)) {
		return RR_ERR_INVALID;
	}

	return RR_OK;
}

rr_status_t rr_drop_encode(const rr_drop_t *d, uint8_t *out, size_t *len)
{
	if (rr_drop_check(d) != RR_OK) {
		return RR_ERR_INVALID;
	}

	size_t n = strlen(d->name);

	memset(out, 0, RR_DROP_HEAD_BYTES);
	out[0] = RR_DROP_PAYLOAD_VERSION;
	rr_put_le32(out + 4, d->topic_id);
	rr_put_le32(out + 8, (uint32_t) n);
	memcpy(out + RR_DROP_HEAD_BYTES, d->name, n);
	*len = RR_DROP_HEAD_BYTES + n;
	return RR_OK;
}

rr_status_t rr_drop_decode(const uint8_t *in, size_t len, rr_drop_t *out)
{
	if (len < RR_DROP_HEAD_BYTES || in[0] != RR_DROP_PAYLOAD_VERSION || in[1] != 0 ||
	    rr_get_le16(in + 2) != 0) {
		return RR_ERR_CORRUPT;
	}

	uint32_t n = rr_get_le32(in + 8);

	if (n == 0 || n >= RR_TOPIC_NAME_MAX || len != RR_DROP_HEAD_BYTES + (size_t) n) {
		return RR_ERR_CORRUPT;
	}

	rr_drop_t d;

	memset(&d, 0, sizeof(d));
	d.topic_id = rr_get_le32(in + 4);
	memcpy(d.name, in + RR_DROP_HEAD_BYTES, n);

	if (rr_drop_check(&d) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	*out = d;
	return RR_OK;
}
