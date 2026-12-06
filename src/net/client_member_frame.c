/* SPDX-License-Identifier: Apache-2.0 */

#include <stdbool.h>
#include <string.h>

#include "net_address_internal.h"
#include "ratchet/core/endian.h"
#include "ratchet/net/client_frame.h"

static bool host_char_ok(char ch)
{
	return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
	       ch == '.' || ch == '-' || ch == ':' || ch == '_';
}

bool rr_net_member_address_valid(const char *host, size_t host_len, uint16_t port)
{
	if (port == 0 || host_len == 0 || host_len > RR_NET_HOST_MAX) {
		return false;
	}

	for (size_t i = 0; i < host_len; i++) {
		if (!host_char_ok(host[i])) {
			return false;
		}
	}

	return true;
}

rr_status_t rr_net_member_add_encode(const rr_net_member_add_t *m, uint8_t *out, size_t *len)
{
	size_t host_len = strnlen(m->host, sizeof(m->host));

	if (!rr_net_member_address_valid(m->host, host_len, m->port) ||
	    (m->flags & ~RR_NET_MEMBER_READ_ONLY) != 0) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le16(out + 4, m->port);
	out[6] = m->flags;
	out[7] = (uint8_t) host_len;
	memcpy(out + RR_NET_MEMBER_ADD_FIXED, m->host, host_len);
	*len = RR_NET_MEMBER_ADD_FIXED + host_len;
	return RR_OK;
}

rr_status_t rr_net_member_add_decode(const uint8_t *body, size_t len, rr_net_member_add_t *out)
{
	if (len < RR_NET_MEMBER_ADD_FIXED || body[7] > RR_NET_HOST_MAX ||
	    len != RR_NET_MEMBER_ADD_FIXED + body[7]) {
		return RR_ERR_CORRUPT;
	}

	memset(out, 0, sizeof(*out));
	out->request_id = rr_get_le32(body);
	out->port = rr_get_le16(body + 4);
	out->flags = body[6];
	memcpy(out->host, body + RR_NET_MEMBER_ADD_FIXED, body[7]);

	if ((out->flags & ~RR_NET_MEMBER_READ_ONLY) != 0 ||
	    !rr_net_member_address_valid(out->host, body[7], out->port)) {
		return RR_ERR_CORRUPT;
	}

	return RR_OK;
}

rr_status_t rr_net_member_change_encode(const rr_net_member_change_t *m, uint8_t *out, size_t *len)
{
	size_t host_len = strnlen(m->host, sizeof(m->host));

	if (!rr_net_member_address_valid(m->host, host_len, m->port)) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le16(out + 4, m->port);
	out[6] = (uint8_t) host_len;
	memcpy(out + RR_NET_MEMBER_CHANGE_FIXED, m->host, host_len);
	*len = RR_NET_MEMBER_CHANGE_FIXED + host_len;
	return RR_OK;
}

rr_status_t rr_net_member_change_decode(const uint8_t *body, size_t len,
                                        rr_net_member_change_t *out)
{
	if (len < RR_NET_MEMBER_CHANGE_FIXED || body[6] > RR_NET_HOST_MAX ||
	    len != RR_NET_MEMBER_CHANGE_FIXED + body[6]) {
		return RR_ERR_CORRUPT;
	}

	memset(out, 0, sizeof(*out));
	out->request_id = rr_get_le32(body);
	out->port = rr_get_le16(body + 4);
	memcpy(out->host, body + RR_NET_MEMBER_CHANGE_FIXED, body[6]);
	return rr_net_member_address_valid(out->host, body[6], out->port) ? RR_OK : RR_ERR_CORRUPT;
}

void rr_net_member_ok_encode(uint32_t request_id, int32_t node_id,
                             uint8_t out[RR_NET_MEMBER_OK_BYTES])
{
	rr_put_le32(out, request_id);
	rr_put_le32(out + 4, (uint32_t) node_id);
}

rr_status_t rr_net_member_ok_decode(const uint8_t *body, size_t len, uint32_t *request_id,
                                    int32_t *node_id)
{
	if (len != RR_NET_MEMBER_OK_BYTES) {
		return RR_ERR_CORRUPT;
	}

	uint32_t id = rr_get_le32(body + 4);

	if (id == 0 || id > (uint32_t) INT32_MAX) {
		return RR_ERR_CORRUPT;
	}

	*request_id = rr_get_le32(body);
	*node_id = (int32_t) id;
	return RR_OK;
}
