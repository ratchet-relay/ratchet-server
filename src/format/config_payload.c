/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/config_payload.h"

static int host_char_ok(char ch)
{
	return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
	       ch == '.' || ch == '-' || ch == ':' || ch == '[' || ch == ']' || ch == '_';
}

static int valid(const rr_config_change_t *c)
{
	size_t host_len = strnlen(c->host, sizeof(c->host));

	if (c->node_id <= 0 || c->op < RR_CONFIG_ADD_NONVOTING || c->op > RR_CONFIG_REMOVE ||
	    host_len > RR_NODE_HOST_MAX) {
		return 0;
	}

	if (c->op != RR_CONFIG_ADD_NONVOTING) {
		return c->port == 0 && host_len == 0 && !c->read_only;
	}

	if (c->port == 0 || host_len == 0) {
		return 0;
	}

	for (size_t i = 0; i < host_len; i++) {
		if (!host_char_ok(c->host[i])) {
			return 0;
		}
	}

	return 1;
}

rr_status_t rr_config_payload_encode(const rr_config_change_t *c, uint8_t *out, size_t *len)
{
	if (!valid(c)) {
		return RR_ERR_INVALID;
	}

	size_t host_len = strlen(c->host);

	out[0] = (uint8_t) RR_CONFIG_PAYLOAD_VERSION;
	out[1] = (uint8_t) c->op;
	out[2] = c->read_only ? (uint8_t) RR_CONFIG_FLAG_READ_ONLY : 0u;
	out[3] = 0;
	rr_put_le32(out + 4, (uint32_t) c->node_id);
	rr_put_le16(out + 8, c->port);
	out[10] = (uint8_t) host_len;
	rr_put_le64(out + 11, c->follows);
	memcpy(out + RR_CONFIG_PAYLOAD_FIXED_BYTES, c->host, host_len);
	*len = RR_CONFIG_PAYLOAD_FIXED_BYTES + host_len;

	return RR_OK;
}

rr_status_t rr_config_payload_decode(const uint8_t *in, size_t len, rr_config_change_t *out)
{
	if (len < RR_CONFIG_PAYLOAD_FIXED_BYTES || in[0] != RR_CONFIG_PAYLOAD_VERSION ||
	    (in[2] & ~RR_CONFIG_FLAG_READ_ONLY) != 0 || in[3] != 0) {
		return RR_ERR_CORRUPT;
	}

	size_t host_len = in[10];
	uint32_t id = rr_get_le32(in + 4);

	if (len != RR_CONFIG_PAYLOAD_FIXED_BYTES + host_len || host_len > RR_NODE_HOST_MAX || id == 0 ||
	    id > (uint32_t) INT32_MAX) {
		return RR_ERR_CORRUPT;
	}

	memset(out, 0, sizeof(*out));
	out->op = (rr_config_op_t) in[1];
	out->read_only = (in[2] & RR_CONFIG_FLAG_READ_ONLY) != 0;
	out->node_id = (int32_t) id;
	out->port = rr_get_le16(in + 8);
	out->follows = rr_get_le64(in + 11);
	memcpy(out->host, in + RR_CONFIG_PAYLOAD_FIXED_BYTES, host_len);

	return valid(out) ? RR_OK : RR_ERR_CORRUPT;
}
