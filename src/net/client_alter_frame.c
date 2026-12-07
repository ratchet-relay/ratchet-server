/* SPDX-License-Identifier: Apache-2.0 */

#include <stdbool.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/net/client_frame.h"

#define ALTER_FLAGS_ALL (RR_NET_ALTER_DRY_RUN | RR_NET_ALTER_CONFIRM_REDUCTION)
#define ALTER_MASK_ALL (RR_NET_ALTER_RETENTION | RR_NET_ALTER_MAX_MESSAGE | RR_NET_ALTER_SEGMENT)

/* A value is sent only with its mask bit. */
static bool alter_fields_ok(const rr_net_topic_alter_t *m)
{
	return (m->flags & ~ALTER_FLAGS_ALL) == 0 && m->mask != 0 && (m->mask & ~ALTER_MASK_ALL) == 0 &&
	       ((m->mask & RR_NET_ALTER_MAX_MESSAGE) != 0 || m->max_message_bytes == 0) &&
	       ((m->mask & RR_NET_ALTER_SEGMENT) != 0 || m->segment_bytes == 0) &&
	       ((m->mask & RR_NET_ALTER_RETENTION) != 0 || m->retention_ms == 0);
}

rr_status_t rr_net_topic_alter_encode(const rr_net_topic_alter_t *m, uint8_t *out, size_t *len)
{
	size_t nlen = strnlen(m->name, RR_NET_TOPIC_NAME_BYTES + 1u);

	if (nlen > RR_NET_TOPIC_NAME_BYTES || !rr_topic_name_valid(m->name) || !alter_fields_ok(m)) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le16(out + 4, m->flags);
	rr_put_le16(out + 6, (uint16_t) nlen);
	rr_put_le32(out + 8, m->mask);
	rr_put_le32(out + 12, m->expected_version);
	rr_put_le32(out + 16, m->max_message_bytes);
	rr_put_le64(out + 20, m->segment_bytes);
	rr_put_le64(out + 28, m->retention_ms);
	memcpy(out + RR_NET_TOPIC_ALTER_FIXED, m->name, nlen);
	*len = RR_NET_TOPIC_ALTER_FIXED + nlen;
	return RR_OK;
}

rr_status_t rr_net_topic_alter_decode(const uint8_t *body, size_t len, rr_net_topic_alter_t *out)
{
	if (len < RR_NET_TOPIC_ALTER_FIXED) {
		return RR_ERR_CORRUPT;
	}

	size_t nlen = rr_get_le16(body + 6);

	if (nlen == 0 || nlen > RR_NET_TOPIC_NAME_BYTES || len != RR_NET_TOPIC_ALTER_FIXED + nlen) {
		return RR_ERR_CORRUPT;
	}

	rr_net_topic_alter_t m;

	memset(&m, 0, sizeof(m));
	m.request_id = rr_get_le32(body);
	m.flags = rr_get_le16(body + 4);
	m.mask = rr_get_le32(body + 8);
	m.expected_version = rr_get_le32(body + 12);
	m.max_message_bytes = rr_get_le32(body + 16);
	m.segment_bytes = rr_get_le64(body + 20);
	m.retention_ms = rr_get_le64(body + 28);
	memcpy(m.name, body + RR_NET_TOPIC_ALTER_FIXED, nlen);

	if (!rr_topic_name_valid(m.name) || !alter_fields_ok(&m)) {
		return RR_ERR_CORRUPT;
	}

	*out = m;
	return RR_OK;
}

void rr_net_topic_alter_ok_encode(const rr_net_topic_alter_ok_t *m, uint8_t *out)
{
	rr_put_le32(out, m->request_id);
	rr_put_le16(out + 4, m->flags);
	rr_put_le16(out + 6, 0);
	rr_put_le64(out + 8, m->index);
	rr_put_le32(out + 16, m->topic_id);
	rr_put_le32(out + 20, m->settings_version);
	rr_put_le32(out + 24, m->changed);
	rr_put_le32(out + 28, m->reductions);
	rr_put_le64(out + 32, m->old_retention_ms);
	rr_put_le64(out + 40, m->new_retention_ms);
	rr_put_le32(out + 48, m->old_max_message_bytes);
	rr_put_le32(out + 52, m->new_max_message_bytes);
	rr_put_le64(out + 56, m->old_segment_bytes);
	rr_put_le64(out + 64, m->new_segment_bytes);
	rr_put_le32(out + 72, m->detach_files);
	rr_put_le32(out + 76, 0);
	rr_put_le64(out + 80, m->detach_bytes);
	rr_put_le64(out + 88, m->detach_messages);
}

rr_status_t rr_net_topic_alter_ok_decode(const uint8_t *body, size_t len,
                                         rr_net_topic_alter_ok_t *out)
{
	if (len != RR_NET_TOPIC_ALTER_OK_BYTES || rr_get_le16(body + 6) != 0 ||
	    rr_get_le32(body + 76) != 0 ||
	    (rr_get_le16(body + 4) & ~(RR_NET_ALTER_DRY_RUN | RR_NET_ALTER_NOT_HOSTED)) != 0 ||
	    (rr_get_le32(body + 24) & ~ALTER_MASK_ALL) != 0 ||
	    (rr_get_le32(body + 28) & ~ALTER_MASK_ALL) != 0) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->flags = rr_get_le16(body + 4);
	out->index = rr_get_le64(body + 8);
	out->topic_id = rr_get_le32(body + 16);
	out->settings_version = rr_get_le32(body + 20);
	out->changed = rr_get_le32(body + 24);
	out->reductions = rr_get_le32(body + 28);
	out->old_retention_ms = rr_get_le64(body + 32);
	out->new_retention_ms = rr_get_le64(body + 40);
	out->old_max_message_bytes = rr_get_le32(body + 48);
	out->new_max_message_bytes = rr_get_le32(body + 52);
	out->old_segment_bytes = rr_get_le64(body + 56);
	out->new_segment_bytes = rr_get_le64(body + 64);
	out->detach_files = rr_get_le32(body + 72);
	out->detach_bytes = rr_get_le64(body + 80);
	out->detach_messages = rr_get_le64(body + 88);
	return RR_OK;
}
