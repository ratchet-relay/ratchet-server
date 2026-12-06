/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "net_address_internal.h"
#include "ratchet/core/endian.h"
#include "ratchet/net/client_frame.h"

/* No node means port 0 and no host: the leader picks the target. */
static bool target_valid(const char *host, size_t host_len, uint16_t port)
{
	return (port == 0 && host_len == 0) || rr_net_member_address_valid(host, host_len, port);
}

static bool group_valid(const char *group, size_t len)
{
	return len > 0 && len <= RR_NET_TOPIC_NAME_BYTES && memchr(group, '\0', len) == NULL;
}

rr_status_t rr_net_leader_transfer_encode(const rr_net_leader_transfer_t *m, uint8_t *out,
                                          size_t *len)
{
	size_t host_len = strnlen(m->host, sizeof(m->host));
	size_t group_len = strnlen(m->group, sizeof(m->group));

	if (!target_valid(m->host, host_len, m->port) || !group_valid(m->group, group_len)) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le16(out + 4, m->port);
	out[6] = (uint8_t) host_len;
	out[7] = (uint8_t) group_len;
	memcpy(out + RR_NET_LEADER_TRANSFER_FIXED, m->host, host_len);
	memcpy(out + RR_NET_LEADER_TRANSFER_FIXED + host_len, m->group, group_len);
	*len = RR_NET_LEADER_TRANSFER_FIXED + host_len + group_len;
	return RR_OK;
}

rr_status_t rr_net_leader_transfer_decode(const uint8_t *body, size_t len,
                                          rr_net_leader_transfer_t *out)
{
	if (len < RR_NET_LEADER_TRANSFER_FIXED || body[6] > RR_NET_HOST_MAX ||
	    len != RR_NET_LEADER_TRANSFER_FIXED + (size_t) body[6] + body[7]) {
		return RR_ERR_CORRUPT;
	}

	memset(out, 0, sizeof(*out));
	out->request_id = rr_get_le32(body);
	out->port = rr_get_le16(body + 4);
	memcpy(out->host, body + RR_NET_LEADER_TRANSFER_FIXED, body[6]);
	memcpy(out->group, body + RR_NET_LEADER_TRANSFER_FIXED + body[6], body[7]);

	if (!target_valid(out->host, body[6], out->port) || !group_valid(out->group, body[7])) {
		return RR_ERR_CORRUPT;
	}

	return RR_OK;
}

void rr_net_leader_transfer_ok_encode(const rr_net_leader_transfer_ok_t *m,
                                      uint8_t out[RR_NET_LEADER_TRANSFER_OK_BYTES])
{
	rr_put_le32(out, m->request_id);
	rr_put_le32(out + 4, (uint32_t) m->node_id);
	rr_put_le64(out + 8, m->term);
}

rr_status_t rr_net_leader_transfer_ok_decode(const uint8_t *body, size_t len,
                                             rr_net_leader_transfer_ok_t *out)
{
	if (len != RR_NET_LEADER_TRANSFER_OK_BYTES) {
		return RR_ERR_CORRUPT;
	}

	uint32_t id = rr_get_le32(body + 4);

	if (id == 0 || id > (uint32_t) INT32_MAX) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->node_id = (int32_t) id;
	out->term = rr_get_le64(body + 8);
	return RR_OK;
}
