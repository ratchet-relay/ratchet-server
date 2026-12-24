/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/net/client_frame.h"

#define DROP_FLAGS_ALL (RR_NET_DROP_DRY_RUN | RR_NET_DROP_ABORT_TXNS)

rr_status_t rr_net_topic_drop_encode(const rr_net_topic_drop_t *m, uint8_t *out, size_t *len)
{
	size_t nlen = strnlen(m->name, RR_NET_TOPIC_NAME_BYTES + 1u);

	if (nlen > RR_NET_TOPIC_NAME_BYTES || !rr_topic_name_valid(m->name) ||
	    (m->flags & ~DROP_FLAGS_ALL) != 0) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le16(out + 4, m->flags);
	rr_put_le16(out + 6, (uint16_t) nlen);
	memcpy(out + RR_NET_TOPIC_DROP_FIXED, m->name, nlen);
	*len = RR_NET_TOPIC_DROP_FIXED + nlen;
	return RR_OK;
}

rr_status_t rr_net_topic_drop_decode(const uint8_t *body, size_t len, rr_net_topic_drop_t *out)
{
	if (len < RR_NET_TOPIC_DROP_FIXED) {
		return RR_ERR_CORRUPT;
	}

	size_t nlen = rr_get_le16(body + 6);
	uint16_t flags = rr_get_le16(body + 4);

	if (nlen == 0 || nlen > RR_NET_TOPIC_NAME_BYTES || len != RR_NET_TOPIC_DROP_FIXED + nlen ||
	    (flags & ~DROP_FLAGS_ALL) != 0) {
		return RR_ERR_CORRUPT;
	}

	rr_net_topic_drop_t m;

	memset(&m, 0, sizeof(m));
	m.request_id = rr_get_le32(body);
	m.flags = flags;
	memcpy(m.name, body + RR_NET_TOPIC_DROP_FIXED, nlen);

	if (!rr_topic_name_valid(m.name)) {
		return RR_ERR_CORRUPT;
	}

	*out = m;
	return RR_OK;
}

void rr_net_topic_drop_ok_encode(const rr_net_topic_drop_ok_t *m, uint8_t *out, size_t *len)
{
	size_t glen = strnlen(m->group, RR_NET_TOPIC_NAME_BYTES);

	rr_put_le32(out, m->request_id);
	rr_put_le16(out + 4, m->flags);
	rr_put_le16(out + 6, 0);
	rr_put_le64(out + 8, m->index);
	rr_put_le32(out + 16, m->topic_id);
	rr_put_le32(out + 20, m->partitions);
	rr_put_le64(out + 24, m->messages);
	rr_put_le64(out + 32, m->bytes);
	rr_put_le32(out + 40, m->acl_rules);
	rr_put_le32(out + 44, m->consumers);
	rr_put_le32(out + 48, m->cursors);
	rr_put_le32(out + 52, m->staged_txns);
	rr_put_le32(out + 56, m->prepared_txns);
	rr_put_le64(out + 60, m->group_bytes);
	rr_put_le16(out + 68, (uint16_t) glen);
	memcpy(out + RR_NET_TOPIC_DROP_OK_FIXED, m->group, glen);
	*len = RR_NET_TOPIC_DROP_OK_FIXED + glen;
}

rr_status_t rr_net_topic_drop_ok_decode(const uint8_t *body, size_t len,
                                        rr_net_topic_drop_ok_t *out)
{
	if (len < RR_NET_TOPIC_DROP_OK_FIXED) {
		return RR_ERR_CORRUPT;
	}

	uint16_t flags = rr_get_le16(body + 4);
	uint64_t group_bytes = rr_get_le64(body + 60);
	size_t glen = rr_get_le16(body + 68);
	char group[RR_NET_TOPIC_NAME_BYTES + 1] = {0};

	if (glen > RR_NET_TOPIC_NAME_BYTES || len != RR_NET_TOPIC_DROP_OK_FIXED + glen ||
	    rr_get_le16(body + 6) != 0 ||
	    (flags & ~(RR_NET_DROP_DRY_RUN | RR_NET_DROP_NOT_HOSTED)) != 0) {
		return RR_ERR_CORRUPT;
	}

	memcpy(group, body + RR_NET_TOPIC_DROP_OK_FIXED, glen);

	if (glen == 0 ? group_bytes != 0 : strlen(group) != glen || !rr_topic_name_valid(group)) {
		return RR_ERR_CORRUPT;
	}

	memcpy(out->group, group, sizeof(group));
	out->group_bytes = group_bytes;
	out->request_id = rr_get_le32(body);
	out->flags = flags;
	out->index = rr_get_le64(body + 8);
	out->topic_id = rr_get_le32(body + 16);
	out->partitions = rr_get_le32(body + 20);
	out->messages = rr_get_le64(body + 24);
	out->bytes = rr_get_le64(body + 32);
	out->acl_rules = rr_get_le32(body + 40);
	out->consumers = rr_get_le32(body + 44);
	out->cursors = rr_get_le32(body + 48);
	out->staged_txns = rr_get_le32(body + 52);
	out->prepared_txns = rr_get_le32(body + 56);
	return RR_OK;
}
