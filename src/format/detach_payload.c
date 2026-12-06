/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/detach_payload.h"

rr_status_t rr_detach_check(const rr_detach_t *d)
{
	if (d->topic_id == 0 || d->first_seq == 0 || d->part_count == 0 ||
	    d->part_count > RR_TOPIC_PARTITIONS_MAX) {
		return RR_ERR_INVALID;
	}

	return RR_OK;
}

rr_status_t rr_detach_encode(const rr_detach_t *d, uint8_t *out, size_t *len)
{
	if (rr_detach_check(d) != RR_OK) {
		return RR_ERR_INVALID;
	}

	memset(out, 0, RR_DETACH_HEAD_BYTES);
	out[0] = RR_DETACH_PAYLOAD_VERSION;
	rr_put_le32(out + 4, d->topic_id);
	rr_put_le64(out + 8, d->first_seq);
	rr_put_le32(out + 16, d->part_count);

	for (uint32_t p = 0; p < d->part_count; p++) {
		rr_put_le64(out + RR_DETACH_HEAD_BYTES + 8u * (size_t) p, d->floors[p]);
	}

	*len = RR_DETACH_HEAD_BYTES + 8u * (size_t) d->part_count;
	return RR_OK;
}

rr_status_t rr_detach_decode(const uint8_t *in, size_t len, rr_detach_t *out)
{
	if (len < RR_DETACH_HEAD_BYTES || in[0] != RR_DETACH_PAYLOAD_VERSION || in[1] != 0 ||
	    rr_get_le16(in + 2) != 0 || rr_get_le32(in + 20) != 0) {
		return RR_ERR_CORRUPT;
	}

	rr_detach_t d;

	memset(&d, 0, sizeof(d));
	d.topic_id = rr_get_le32(in + 4);
	d.first_seq = rr_get_le64(in + 8);
	d.part_count = rr_get_le32(in + 16);

	if (rr_detach_check(&d) != RR_OK || len != RR_DETACH_HEAD_BYTES + 8u * (size_t) d.part_count) {
		return RR_ERR_CORRUPT;
	}

	for (uint32_t p = 0; p < d.part_count; p++) {
		d.floors[p] = rr_get_le64(in + RR_DETACH_HEAD_BYTES + 8u * (size_t) p);
	}

	*out = d;
	return RR_OK;
}
