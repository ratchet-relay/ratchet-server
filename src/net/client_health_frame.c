#include <stdbool.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/net/client_frame.h"

void rr_net_health_encode(uint32_t request_id, uint8_t out[RR_NET_HEALTH_BYTES])
{
	rr_put_le32(out, request_id);
}

rr_status_t rr_net_health_decode(const uint8_t *body, size_t len, uint32_t *request_id)
{
	if (len != RR_NET_HEALTH_BYTES) {
		return RR_ERR_CORRUPT;
	}

	*request_id = rr_get_le32(body);
	return RR_OK;
}

rr_status_t rr_net_health_ok_encode(const rr_net_health_ok_t *m,
                                    uint8_t out[RR_NET_HEALTH_OK_BYTES])
{
	if (m->state > RR_NET_HEALTH_STATE_UNHEALTHY) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	out[4] = m->state;
	memset(out + 5, 0, 3);
	rr_put_le32(out + 8, m->reasons);
	return RR_OK;
}

rr_status_t rr_net_health_ok_decode(const uint8_t *body, size_t len, rr_net_health_ok_t *out)
{
	if (len != RR_NET_HEALTH_OK_BYTES || body[4] > RR_NET_HEALTH_STATE_UNHEALTHY || body[5] != 0 ||
	    body[6] != 0 || body[7] != 0) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->state = body[4];
	out->reasons = rr_get_le32(body + 8);
	return RR_OK;
}

rr_status_t rr_net_node_health_encode(uint8_t state, uint32_t reasons,
                                      uint8_t out[RR_NET_NODE_HEALTH_BYTES])
{
	if (state > RR_NET_HEALTH_STATE_UNHEALTHY) {
		return RR_ERR_INVALID;
	}

	out[0] = state;
	memset(out + 1, 0, 3);
	rr_put_le32(out + 4, reasons);
	return RR_OK;
}

rr_status_t rr_net_node_health_decode(const uint8_t *body, size_t len, uint8_t *state,
                                      uint32_t *reasons)
{
	if (len != RR_NET_NODE_HEALTH_BYTES || body[0] > RR_NET_HEALTH_STATE_UNHEALTHY ||
	    body[1] != 0 || body[2] != 0 || body[3] != 0) {
		return RR_ERR_CORRUPT;
	}

	*state = body[0];
	*reasons = rr_get_le32(body + 4);
	return RR_OK;
}

void rr_net_node_list_encode(uint32_t request_id, uint8_t out[RR_NET_NODE_LIST_BYTES])
{
	rr_put_le32(out, request_id);
}

rr_status_t rr_net_node_list_decode(const uint8_t *body, size_t len, uint32_t *request_id)
{
	if (len != RR_NET_NODE_LIST_BYTES) {
		return RR_ERR_CORRUPT;
	}

	*request_id = rr_get_le32(body);
	return RR_OK;
}

static bool row_valid(const rr_net_node_row_t *r, size_t host_len)
{
	bool state_ok =
	    r->state <= RR_NET_HEALTH_STATE_UNHEALTHY || r->state == RR_NET_NODE_STATE_UNKNOWN;

	return state_ok && host_len <= RR_NET_NODE_HOST_MAX &&
	       (r->flags & ~(RR_NET_NODE_VOTING | RR_NET_NODE_LEADER | RR_NET_NODE_SELF |
	                     RR_NET_NODE_READ_ONLY)) == 0;
}

rr_status_t rr_net_node_list_ok_encode(const rr_net_node_list_ok_t *m, uint8_t *out, size_t *len)
{
	size_t p = RR_NET_NODE_LIST_OK_FIXED;

	if (m->count > RR_NET_NODES_MAX) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le32(out + 4, m->count);

	if (rr_net_settings_encode(&m->settings, out + p) != RR_OK) {
		return RR_ERR_INVALID;
	}

	p += RR_NET_SETTINGS_BYTES;

	for (uint32_t i = 0; i < m->count; i++) {
		const rr_net_node_row_t *r = &m->rows[i];
		size_t hn = strnlen(r->host, RR_NET_NODE_HOST_MAX + 1u);

		if (!row_valid(r, hn)) {
			return RR_ERR_INVALID;
		}

		rr_put_le32(out + p, (uint32_t) r->id);
		out[p + 4] = r->flags;
		out[p + 5] = r->state;
		rr_put_le16(out + p + 6, r->port);
		rr_put_le32(out + p + 8, r->reasons);
		rr_put_le32(out + p + 12, r->age_ms);
		out[p + 16] = (uint8_t) hn;
		memcpy(out + p + RR_NET_NODE_ROW_FIXED, r->host, hn);
		p += RR_NET_NODE_ROW_FIXED + hn;
	}

	*len = p;
	return RR_OK;
}

rr_status_t rr_net_node_list_ok_decode(const uint8_t *body, size_t len, rr_net_node_list_ok_t *out)
{
	size_t p = RR_NET_NODE_LIST_OK_FIXED;

	if (len < RR_NET_NODE_LIST_OK_FIXED + RR_NET_SETTINGS_BYTES) {
		return RR_ERR_CORRUPT;
	}

	uint32_t count = rr_get_le32(body + 4);

	if (count > RR_NET_NODES_MAX) {
		return RR_ERR_CORRUPT;
	}

	memset(out, 0, sizeof(*out));
	out->request_id = rr_get_le32(body);
	out->count = count;

	if (rr_net_settings_decode(body + p, RR_NET_SETTINGS_BYTES, &out->settings) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	p += RR_NET_SETTINGS_BYTES;

	for (uint32_t i = 0; i < count; i++) {
		rr_net_node_row_t *r = &out->rows[i];

		if (len - p < RR_NET_NODE_ROW_FIXED) {
			return RR_ERR_CORRUPT;
		}

		size_t hn = body[p + 16];

		r->id = (int32_t) rr_get_le32(body + p);
		r->flags = body[p + 4];
		r->state = body[p + 5];
		r->port = rr_get_le16(body + p + 6);
		r->reasons = rr_get_le32(body + p + 8);
		r->age_ms = rr_get_le32(body + p + 12);

		if (!row_valid(r, hn) || len - p - RR_NET_NODE_ROW_FIXED < hn) {
			return RR_ERR_CORRUPT;
		}

		memcpy(r->host, body + p + RR_NET_NODE_ROW_FIXED, hn);
		p += RR_NET_NODE_ROW_FIXED + hn;
	}

	return p == len ? RR_OK : RR_ERR_CORRUPT;
}
