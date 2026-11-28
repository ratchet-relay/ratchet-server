#include <string.h>

#include "core/endian.h"
#include "core/limits.h"
#include "format/topic_payload.h"

rr_status_t rr_topic_def_check(const rr_topic_def_t *d)
{
	if (d->topic_id == 0 || d->partition_count == 0 ||
	    d->partition_count > RR_TOPIC_PARTITIONS_MAX || d->encrypted > 1 ||
	    d->max_message_bytes == 0 || d->max_message_bytes > RR_MESSAGE_HARD_MAX_BYTES ||
	    d->segment_bytes == 0 || memchr(d->name, '\0', sizeof(d->name)) == NULL ||
	    !rr_topic_name_valid(d->name)) {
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
	out[3] = 0;
	rr_put_le32(out + 4, d->topic_id);
	rr_put_le32(out + 8, d->partition_count);
	rr_put_le32(out + 12, d->max_message_bytes);
	rr_put_le64(out + 16, d->segment_bytes);
	rr_put_le64(out + 24, d->retention_ms);
	memcpy(out + RR_TOPIC_PAYLOAD_FIXED_BYTES, d->name, name_len);
	*len = RR_TOPIC_PAYLOAD_FIXED_BYTES + name_len;
	return RR_OK;
}

rr_status_t rr_topic_payload_decode(const uint8_t *in, size_t len, rr_topic_def_t *out)
{
	if (len < RR_TOPIC_PAYLOAD_V1_FIXED_BYTES ||
	    (in[0] != 1u && in[0] != RR_TOPIC_PAYLOAD_VERSION)) {
		return RR_ERR_CORRUPT;
	}

	size_t fixed = in[0] == 1u ? RR_TOPIC_PAYLOAD_V1_FIXED_BYTES : RR_TOPIC_PAYLOAD_FIXED_BYTES;

	if (len < fixed || (in[1] & ~RR_TOPIC_FLAG_ENCRYPTED) != 0 || in[3] != 0 ||
	    len != fixed + (size_t) in[2] || in[2] >= RR_TOPIC_NAME_MAX) {
		return RR_ERR_CORRUPT;
	}

	rr_topic_def_t d;

	memset(&d, 0, sizeof(d));
	d.encrypted = (in[1] & RR_TOPIC_FLAG_ENCRYPTED) != 0;
	d.topic_id = rr_get_le32(in + 4);
	d.partition_count = rr_get_le32(in + 8);
	d.max_message_bytes = rr_get_le32(in + 12);
	d.segment_bytes = rr_get_le64(in + 16);
	d.retention_ms = in[0] == 1u ? 0 : rr_get_le64(in + 24);
	memcpy(d.name, in + fixed, in[2]);

	if (rr_topic_def_check(&d) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	*out = d;
	return RR_OK;
}
