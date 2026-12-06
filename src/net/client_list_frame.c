/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/net/client_frame.h"

rr_status_t rr_net_topic_list_encode(const rr_net_topic_list_t *m, uint8_t *out, size_t *len)
{
	size_t plen = strnlen(m->pattern, RR_NET_ACL_TOPIC_MAX + 1u);

	if (plen > RR_NET_ACL_TOPIC_MAX || (plen > 0 && !rr_acl_topic_valid(m->pattern))) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le32(out + 4, m->index);
	rr_put_le16(out + 8, (uint16_t) plen);
	rr_put_le16(out + 10, 0);
	memcpy(out + RR_NET_TOPIC_LIST_FIXED, m->pattern, plen);
	*len = RR_NET_TOPIC_LIST_FIXED + plen;
	return RR_OK;
}

rr_status_t rr_net_topic_list_decode(const uint8_t *body, size_t len, rr_net_topic_list_t *out)
{
	if (len < RR_NET_TOPIC_LIST_FIXED || rr_get_le16(body + 10) != 0) {
		return RR_ERR_CORRUPT;
	}

	size_t plen = rr_get_le16(body + 8);

	if (plen > RR_NET_ACL_TOPIC_MAX || len != RR_NET_TOPIC_LIST_FIXED + plen) {
		return RR_ERR_CORRUPT;
	}

	rr_net_topic_list_t m;

	memset(&m, 0, sizeof(m));
	m.request_id = rr_get_le32(body);
	m.index = rr_get_le32(body + 4);
	memcpy(m.pattern, body + RR_NET_TOPIC_LIST_FIXED, plen);

	if (plen > 0 && !rr_acl_topic_valid(m.pattern)) {
		return RR_ERR_CORRUPT;
	}

	*out = m;
	return RR_OK;
}

rr_status_t rr_net_topic_info_encode(const rr_net_topic_info_t *m, uint8_t *out, size_t *len)
{
	size_t nlen = strnlen(m->name, RR_NET_TOPIC_NAME_BYTES + 1u);
	size_t glen = strnlen(m->group, RR_NET_TOPIC_NAME_BYTES + 1u);
	size_t ext_len = 0;

	if (nlen > RR_NET_TOPIC_NAME_BYTES || glen > RR_NET_TOPIC_NAME_BYTES ||
	    rr_net_ext_names_encode(&m->exts, out + RR_NET_TOPIC_INFO_FIXED + nlen + glen, &ext_len) !=
	        RR_OK) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le32(out + 4, m->total);
	rr_put_le32(out + 8, m->index);
	rr_put_le32(out + 12, m->topic_id);
	rr_put_le32(out + 16, m->partition_count);
	rr_put_le32(out + 20, m->max_message_bytes);
	rr_put_le64(out + 24, m->segment_bytes);
	rr_put_le64(out + 32, m->retention_ms);
	rr_put_le64(out + 40, m->messages);
	out[48] = m->encrypted;
	out[49] = m->exts.count;
	rr_put_le16(out + 50, (uint16_t) nlen);
	rr_put_le32(out + 52, m->settings_version);
	rr_put_le32(out + 56, m->ext_version);
	rr_put_le16(out + 60, (uint16_t) glen);
	memcpy(out + RR_NET_TOPIC_INFO_FIXED, m->name, nlen);
	memcpy(out + RR_NET_TOPIC_INFO_FIXED + nlen, m->group, glen);
	*len = RR_NET_TOPIC_INFO_FIXED + nlen + glen + ext_len;
	return RR_OK;
}

rr_status_t rr_net_topic_info_decode(const uint8_t *body, size_t len, rr_net_topic_info_t *out)
{
	if (len < RR_NET_TOPIC_INFO_FIXED || body[48] > 1u) {
		return RR_ERR_CORRUPT;
	}

	size_t nlen = rr_get_le16(body + 50);
	size_t glen = rr_get_le16(body + 60);
	size_t names = nlen + glen;
	size_t used = 0;
	rr_net_ext_names_t exts;

	if (nlen > RR_NET_TOPIC_NAME_BYTES || glen > RR_NET_TOPIC_NAME_BYTES ||
	    len < RR_NET_TOPIC_INFO_FIXED + names ||
	    rr_net_ext_names_decode(body + RR_NET_TOPIC_INFO_FIXED + names,
	                            len - RR_NET_TOPIC_INFO_FIXED - names, body[49], &exts,
	                            &used) != RR_OK ||
	    len != RR_NET_TOPIC_INFO_FIXED + names + used) {
		return RR_ERR_CORRUPT;
	}

	rr_net_topic_info_t m;

	memset(&m, 0, sizeof(m));
	m.request_id = rr_get_le32(body);
	m.total = rr_get_le32(body + 4);
	m.index = rr_get_le32(body + 8);
	m.topic_id = rr_get_le32(body + 12);
	m.partition_count = rr_get_le32(body + 16);
	m.max_message_bytes = rr_get_le32(body + 20);
	m.segment_bytes = rr_get_le64(body + 24);
	m.retention_ms = rr_get_le64(body + 32);
	m.messages = rr_get_le64(body + 40);
	m.encrypted = body[48];
	m.settings_version = rr_get_le32(body + 52);
	m.ext_version = rr_get_le32(body + 56);
	memcpy(m.name, body + RR_NET_TOPIC_INFO_FIXED, nlen);
	memcpy(m.group, body + RR_NET_TOPIC_INFO_FIXED + nlen, glen);
	m.exts = exts;
	*out = m;
	return RR_OK;
}
