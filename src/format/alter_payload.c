/* SPDX-License-Identifier: Apache-2.0 */

#include <stdbool.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/limits.h"
#include "ratchet/format/alter_payload.h"

rr_status_t rr_alter_check(const rr_alter_t *a)
{
	if (a->topic_id == 0 || a->expected_version == 0 || a->mask == 0 ||
	    (a->mask & ~RR_ALTER_MASK_ALL) != 0 || memchr(a->name, '\0', sizeof(a->name)) == NULL ||
	    !rr_topic_name_valid(a->name)) {
		return RR_ERR_INVALID;
	}

	bool max_set = (a->mask & RR_ALTER_MAX_MESSAGE) != 0;
	bool seg_set = (a->mask & RR_ALTER_SEGMENT) != 0;
	bool ret_set = (a->mask & RR_ALTER_RETENTION) != 0;

	if (max_set ? a->max_message_bytes == 0 || a->max_message_bytes > RR_MESSAGE_HARD_MAX_BYTES
	            : a->max_message_bytes != 0) {
		return RR_ERR_INVALID;
	}

	if (seg_set ? a->segment_bytes == 0 : a->segment_bytes != 0) {
		return RR_ERR_INVALID;
	}

	if (!ret_set && a->retention_ms != 0) {
		return RR_ERR_INVALID;
	}

	return RR_OK;
}

rr_status_t rr_alter_encode(const rr_alter_t *a, uint8_t *out, size_t *len)
{
	if (rr_alter_check(a) != RR_OK) {
		return RR_ERR_INVALID;
	}

	size_t n = strlen(a->name);

	memset(out, 0, RR_ALTER_HEAD_BYTES);
	out[0] = RR_ALTER_PAYLOAD_VERSION;
	rr_put_le32(out + 4, a->topic_id);
	rr_put_le32(out + 8, a->expected_version);
	rr_put_le32(out + 12, a->mask);
	rr_put_le32(out + 16, a->max_message_bytes);
	rr_put_le64(out + 20, a->segment_bytes);
	rr_put_le64(out + 28, a->retention_ms);
	rr_put_le32(out + 36, (uint32_t) n);
	memcpy(out + RR_ALTER_HEAD_BYTES, a->name, n);
	*len = RR_ALTER_HEAD_BYTES + n;
	return RR_OK;
}

rr_status_t rr_alter_decode(const uint8_t *in, size_t len, rr_alter_t *out)
{
	if (len < RR_ALTER_HEAD_BYTES || in[0] != RR_ALTER_PAYLOAD_VERSION || in[1] != 0 ||
	    rr_get_le16(in + 2) != 0) {
		return RR_ERR_CORRUPT;
	}

	uint32_t n = rr_get_le32(in + 36);

	if (n == 0 || n >= RR_TOPIC_NAME_MAX || len != RR_ALTER_HEAD_BYTES + (size_t) n) {
		return RR_ERR_CORRUPT;
	}

	rr_alter_t a;

	memset(&a, 0, sizeof(a));
	a.topic_id = rr_get_le32(in + 4);
	a.expected_version = rr_get_le32(in + 8);
	a.mask = rr_get_le32(in + 12);
	a.max_message_bytes = rr_get_le32(in + 16);
	a.segment_bytes = rr_get_le64(in + 20);
	a.retention_ms = rr_get_le64(in + 28);
	memcpy(a.name, in + RR_ALTER_HEAD_BYTES, n);

	if (rr_alter_check(&a) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	*out = a;
	return RR_OK;
}
