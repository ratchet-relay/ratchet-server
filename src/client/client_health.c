/* SPDX-License-Identifier: Apache-2.0 */

#include "client_conn_internal.h"
#include "ratchet/net/client_frame.h"

_Static_assert(RRC_HEALTH_OK == (int) RR_NET_HEALTH_STATE_OK &&
                   RRC_HEALTH_DEGRADED == (int) RR_NET_HEALTH_STATE_DEGRADED &&
                   RRC_HEALTH_UNHEALTHY == (int) RR_NET_HEALTH_STATE_UNHEALTHY &&
                   RRC_HEALTH_EXT_MISSING == RR_NET_HEALTH_EXT_MISSING &&
                   RRC_HEALTH_APPLY_STOPPED == RR_NET_HEALTH_APPLY_STOPPED &&
                   RRC_HEALTH_GROUP_NOT_OPEN == RR_NET_HEALTH_GROUP_NOT_OPEN &&
                   RRC_HEALTH_CLUSTER_HELD_OUT == RR_NET_HEALTH_CLUSTER_HELD_OUT &&
                   RRC_HEALTH_LOG_FULL == RR_NET_HEALTH_LOG_FULL &&
                   RRC_HEALTH_INDEX_STALLED == RR_NET_HEALTH_INDEX_STALLED &&
                   RRC_HEALTH_SEGMENT_STALLED == RR_NET_HEALTH_SEGMENT_STALLED,
               "the public health values are the wire values");

rrc_status_t rrc_health(rrc_conn_t *c, int *state, uint32_t *reasons)
{
	uint8_t body[RR_NET_HEALTH_BYTES];
	uint8_t reply[RR_NET_HEALTH_OK_BYTES];
	size_t rlen = 0;

	if (c == NULL) {
		return RRC_ERR_ARG;
	}

	rr_net_health_encode(c->next_id++, body);

	rrc_status_t rc = rrci_request(c, RR_NET_FRAME_HEALTH, body, sizeof(body),
	                               RR_NET_FRAME_HEALTH_OK, reply, sizeof(reply), &rlen);

	if (rc != RRC_OK) {
		return rc;
	}

	rr_net_health_ok_t ok;

	if (rr_net_health_ok_decode(reply, rlen, &ok) != RR_OK) {
		return RRC_ERR_PROTOCOL;
	}

	if (state != NULL) {
		*state = ok.state;
	}

	if (reasons != NULL) {
		*reasons = ok.reasons;
	}

	return RRC_OK;
}
