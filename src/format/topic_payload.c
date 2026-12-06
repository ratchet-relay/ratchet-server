/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/limits.h"
#include "ratchet/format/topic_payload.h"

rr_status_t rr_topic_def_check(const rr_topic_def_t *d)
{
	if (d->topic_id == 0 || d->group_id == 0 || d->partition_count == 0 ||
	    d->partition_count > RR_TOPIC_PARTITIONS_MAX || d->encrypted > 1 ||
	    d->max_message_bytes == 0 || d->max_message_bytes > RR_MESSAGE_HARD_MAX_BYTES ||
	    d->segment_bytes == 0 || memchr(d->name, '\0', sizeof(d->name)) == NULL ||
	    !rr_topic_name_valid(d->name) || rr_topic_exts_check(d->exts, d->ext_count) != RR_OK) {
		return RR_ERR_INVALID;
	}

	return RR_OK;
}

rr_status_t rr_topic_payload_encode(const rr_topic_def_t *d, uint8_t *out, size_t *len)
{
	if (rr_topic_def_check(d) != RR_OK) {
		return RR_ERR_INVALID;
	}

	size_t name_len = strlen(d->name);

	out[0] = RR_TOPIC_PAYLOAD_VERSION;
	out[1] = d->encrypted ? RR_TOPIC_FLAG_ENCRYPTED : 0;
	out[2] = (uint8_t) name_len;
	out[3] = (uint8_t) d->ext_count;
	rr_put_le32(out + 4, d->topic_id);
	rr_put_le32(out + 8, d->partition_count);
	rr_put_le32(out + 12, d->max_message_bytes);
	rr_put_le64(out + 16, d->segment_bytes);
	rr_put_le64(out + 24, d->retention_ms);
	rr_put_le32(out + 32, d->group_id);
	memcpy(out + RR_TOPIC_PAYLOAD_FIXED_BYTES, d->name, name_len);

	uint8_t *p = out + RR_TOPIC_PAYLOAD_FIXED_BYTES + name_len;

	for (size_t i = 0; i < d->ext_count; i++) {
		size_t n = strlen(d->exts[i].name);

		p[0] = d->exts[i].flags;
		p[1] = (uint8_t) n;
		memcpy(p + 2, d->exts[i].name, n);
		p += 2 + n;
	}

	*len = (size_t) (p - out);
	return RR_OK;
}

rr_status_t rr_topic_payload_decode(const uint8_t *in, size_t len, rr_topic_def_t *out)
{
	if (len < RR_TOPIC_PAYLOAD_FIXED_BYTES || in[0] != RR_TOPIC_PAYLOAD_VERSION ||
	    (in[1] & ~RR_TOPIC_FLAG_ENCRYPTED) != 0 || in[3] > RR_TOPIC_EXTS_MAX ||
	    len < RR_TOPIC_PAYLOAD_FIXED_BYTES + (size_t) in[2]) {
		return RR_ERR_CORRUPT;
	}

	rr_topic_def_t d;

	memset(&d, 0, sizeof(d));
	d.encrypted = (in[1] & RR_TOPIC_FLAG_ENCRYPTED) != 0;
	d.topic_id = rr_get_le32(in + 4);
	d.partition_count = rr_get_le32(in + 8);
	d.max_message_bytes = rr_get_le32(in + 12);
	d.segment_bytes = rr_get_le64(in + 16);
	d.retention_ms = rr_get_le64(in + 24);
	d.group_id = rr_get_le32(in + 32);
	memcpy(d.name, in + RR_TOPIC_PAYLOAD_FIXED_BYTES, in[2]);

	size_t pos = RR_TOPIC_PAYLOAD_FIXED_BYTES + (size_t) in[2];

	d.ext_count = in[3];

	for (size_t i = 0; i < d.ext_count; i++) {
		if (len - pos < 2 || len - pos - 2 < in[pos + 1] || in[pos + 1] >= RR_EXT_NAME_BYTES) {
			return RR_ERR_CORRUPT;
		}

		d.exts[i].flags = in[pos];
		memcpy(d.exts[i].name, in + pos + 2, in[pos + 1]);
		pos += 2 + (size_t) in[pos + 1];
	}

	if (pos != len || rr_topic_def_check(&d) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	*out = d;
	return RR_OK;
}

rr_status_t rr_topic_create_encode(const rr_topic_def_t *d, const char *new_group, uint8_t *out,
                                   size_t *len)
{
	size_t n = strlen(new_group);

	if (n > 0 && !rr_topic_name_valid(new_group)) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_topic_payload_encode(d, out + 1 + n, len);

	if (st == RR_OK) {
		out[0] = (uint8_t) n;
		memcpy(out + 1, new_group, n);
		*len += 1 + n;
	}

	return st;
}

rr_status_t rr_topic_create_decode(const uint8_t *in, size_t len, rr_topic_def_t *out,
                                   char *new_group)
{
	if (len < 1 || len - 1 < in[0]) {
		return RR_ERR_CORRUPT;
	}

	size_t n = in[0];

	memcpy(new_group, in + 1, n);
	new_group[n] = '\0';

	if (strlen(new_group) != n || (n > 0 && !rr_topic_name_valid(new_group))) {
		return RR_ERR_CORRUPT;
	}

	return rr_topic_payload_decode(in + 1 + n, len - 1 - n, out);
}

rr_status_t rr_topic_attach_encode(const rr_topic_def_t *d, uint8_t *out, size_t *len)
{
	if (d->settings_version == 0 || d->ext_version == 0) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_topic_payload_encode(d, out + RR_TOPIC_ATTACH_HEAD_BYTES, len);

	if (st != RR_OK) {
		return st;
	}

	rr_put_le32(out, d->settings_version);
	rr_put_le32(out + 4, d->ext_version);
	*len += RR_TOPIC_ATTACH_HEAD_BYTES;
	return RR_OK;
}

rr_status_t rr_topic_attach_decode(const uint8_t *in, size_t len, rr_topic_def_t *out)
{
	rr_topic_def_t d;

	if (len < RR_TOPIC_ATTACH_HEAD_BYTES || rr_get_le32(in) == 0 || rr_get_le32(in + 4) == 0 ||
	    rr_topic_payload_decode(in + RR_TOPIC_ATTACH_HEAD_BYTES, len - RR_TOPIC_ATTACH_HEAD_BYTES,
	                            &d) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	d.settings_version = rr_get_le32(in);
	d.ext_version = rr_get_le32(in + 4);
	*out = d;
	return RR_OK;
}
