#include <string.h>

#include "core/endian.h"
#include "net/client_frame.h"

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
