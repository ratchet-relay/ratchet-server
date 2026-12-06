/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "net_row_internal.h"
#include "ratchet/core/endian.h"
#include "ratchet/net/client_frame.h"

#define GROUP_FLAGS                                                                                \
	(RR_NET_GROUP_CLUSTER | RR_NET_GROUP_DEFAULT | RR_NET_GROUP_DEGRADED | RR_NET_GROUP_HOSTED |   \
	 RR_NET_GROUP_TRANSFER)

void rr_net_group_list_encode(const rr_net_group_list_t *m, uint8_t out[RR_NET_GROUP_LIST_BYTES])
{
	rr_put_le32(out, m->request_id);
	rr_put_le32(out + 4, m->index);
}

rr_status_t rr_net_group_list_decode(const uint8_t *body, size_t len, rr_net_group_list_t *out)
{
	if (len != RR_NET_GROUP_LIST_BYTES) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->index = rr_get_le32(body + 4);
	return RR_OK;
}

static bool counts_valid(uint8_t flags, uint8_t members, uint8_t tags, size_t zone_len,
                         size_t name_len)
{
	return (flags & ~GROUP_FLAGS) == 0 && members <= RR_NET_NODES_MAX && tags <= RR_NET_TAGS_MAX &&
	       zone_len <= RR_NET_ZONE_MAX && name_len <= RR_NET_TOPIC_NAME_BYTES;
}

rr_status_t rr_net_group_info_encode(const rr_net_group_info_t *m, uint8_t *out, size_t *len)
{
	size_t zn = strnlen(m->zone, RR_NET_ZONE_MAX + 1u);
	size_t nn = strnlen(m->name, RR_NET_TOPIC_NAME_BYTES + 1u);
	size_t p = RR_NET_GROUP_INFO_FIXED;

	if (!counts_valid(m->flags, m->member_count, m->tag_count, zn, nn)) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le32(out + 4, m->count);
	rr_put_le32(out + 8, m->index);
	rr_put_le64(out + 12, m->cluster_applied);
	rr_put_le32(out + 20, (uint32_t) m->leader);
	rr_put_le32(out + 24, m->topic_count);
	rr_put_le64(out + 28, m->txlog_bytes);
	out[36] = m->flags;
	out[37] = m->member_count;
	out[38] = m->tag_count;
	out[39] = (uint8_t) zn;
	rr_put_le16(out + 40, (uint16_t) nn);
	rr_put_le16(out + 42, 0);
	memcpy(out + p, m->name, nn);
	p += nn;
	memcpy(out + p, m->zone, zn);
	p += zn;

	for (uint8_t i = 0; i < m->tag_count; i++) {
		size_t tn = strnlen(m->tags[i], RR_NET_TAG_MAX + 1u);

		if (tn == 0 || tn > RR_NET_TAG_MAX) {
			return RR_ERR_INVALID;
		}

		out[p] = (uint8_t) tn;
		memcpy(out + p + 1, m->tags[i], tn);
		p += 1 + tn;
	}

	for (uint8_t i = 0; i < m->member_count; i++) {
		size_t used = 0;

		if (rr_net_node_row_put(&m->members[i], out + p, &used) != RR_OK) {
			return RR_ERR_INVALID;
		}

		p += used;
	}

	*len = p;
	return RR_OK;
}

rr_status_t rr_net_group_info_decode(const uint8_t *body, size_t len, rr_net_group_info_t *out)
{
	if (len < RR_NET_GROUP_INFO_FIXED || rr_get_le16(body + 42) != 0) {
		return RR_ERR_CORRUPT;
	}

	size_t zn = body[39];
	size_t nn = rr_get_le16(body + 40);
	size_t p = RR_NET_GROUP_INFO_FIXED;

	memset(out, 0, sizeof(*out));
	out->request_id = rr_get_le32(body);
	out->count = rr_get_le32(body + 4);
	out->index = rr_get_le32(body + 8);
	out->cluster_applied = rr_get_le64(body + 12);
	out->leader = (int32_t) rr_get_le32(body + 20);
	out->topic_count = rr_get_le32(body + 24);
	out->txlog_bytes = rr_get_le64(body + 28);
	out->flags = body[36];
	out->member_count = body[37];
	out->tag_count = body[38];

	if (!counts_valid(out->flags, out->member_count, out->tag_count, zn, nn) || len - p < nn + zn) {
		return RR_ERR_CORRUPT;
	}

	memcpy(out->name, body + p, nn);
	p += nn;
	memcpy(out->zone, body + p, zn);
	p += zn;

	for (uint8_t i = 0; i < out->tag_count; i++) {
		if (len - p < 1 || body[p] == 0 || body[p] > RR_NET_TAG_MAX || len - p - 1 < body[p]) {
			return RR_ERR_CORRUPT;
		}

		memcpy(out->tags[i], body + p + 1, body[p]);
		p += 1u + body[p];
	}

	for (uint8_t i = 0; i < out->member_count; i++) {
		size_t used = 0;

		if (rr_net_node_row_get(body + p, len - p, &out->members[i], &used) != RR_OK) {
			return RR_ERR_CORRUPT;
		}

		p += used;
	}

	return p == len ? RR_OK : RR_ERR_CORRUPT;
}
