#include <stdbool.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/net/client_frame.h"

static bool host_char_ok(char ch)
{
	return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
	       ch == '.' || ch == '-' || ch == ':' || ch == '[' || ch == ']' || ch == '_';
}

static bool add_valid(const rr_net_member_add_t *m, size_t host_len)
{
	if (m->node_id <= 0 || m->port == 0 || (m->flags & ~RR_NET_MEMBER_READ_ONLY) != 0 ||
	    host_len == 0 || host_len > RR_NET_MEMBER_HOST_MAX) {
		return false;
	}

	for (size_t i = 0; i < host_len; i++) {
		if (!host_char_ok(m->host[i])) {
			return false;
		}
	}

	return true;
}

rr_status_t rr_net_member_add_encode(const rr_net_member_add_t *m, uint8_t *out, size_t *len)
{
	size_t host_len = strnlen(m->host, sizeof(m->host));

	if (!add_valid(m, host_len)) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le32(out + 4, (uint32_t) m->node_id);
	rr_put_le16(out + 8, m->port);
	out[10] = m->flags;
	out[11] = (uint8_t) host_len;
	memcpy(out + RR_NET_MEMBER_ADD_FIXED, m->host, host_len);
	*len = RR_NET_MEMBER_ADD_FIXED + host_len;
	return RR_OK;
}

rr_status_t rr_net_member_add_decode(const uint8_t *body, size_t len, rr_net_member_add_t *out)
{
	if (len < RR_NET_MEMBER_ADD_FIXED || len != RR_NET_MEMBER_ADD_FIXED + body[11]) {
		return RR_ERR_CORRUPT;
	}

	uint32_t id = rr_get_le32(body + 4);

	if (id > (uint32_t) INT32_MAX) {
		return RR_ERR_CORRUPT;
	}

	memset(out, 0, sizeof(*out));
	out->request_id = rr_get_le32(body);
	out->node_id = (int32_t) id;
	out->port = rr_get_le16(body + 8);
	out->flags = body[10];

	if (body[11] > RR_NET_MEMBER_HOST_MAX) {
		return RR_ERR_CORRUPT;
	}

	memcpy(out->host, body + RR_NET_MEMBER_ADD_FIXED, body[11]);
	return add_valid(out, body[11]) ? RR_OK : RR_ERR_CORRUPT;
}

rr_status_t rr_net_member_change_encode(const rr_net_member_change_t *m,
                                        uint8_t out[RR_NET_MEMBER_CHANGE_BYTES])
{
	if (m->node_id <= 0) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le32(out + 4, (uint32_t) m->node_id);
	return RR_OK;
}

rr_status_t rr_net_member_change_decode(const uint8_t *body, size_t len,
                                        rr_net_member_change_t *out)
{
	if (len != RR_NET_MEMBER_CHANGE_BYTES) {
		return RR_ERR_CORRUPT;
	}

	uint32_t id = rr_get_le32(body + 4);

	if (id == 0 || id > (uint32_t) INT32_MAX) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->node_id = (int32_t) id;
	return RR_OK;
}

void rr_net_member_ok_encode(uint32_t request_id, uint8_t out[RR_NET_MEMBER_OK_BYTES])
{
	rr_put_le32(out, request_id);
}

rr_status_t rr_net_member_ok_decode(const uint8_t *body, size_t len, uint32_t *request_id)
{
	if (len != RR_NET_MEMBER_OK_BYTES) {
		return RR_ERR_CORRUPT;
	}

	*request_id = rr_get_le32(body);
	return RR_OK;
}
