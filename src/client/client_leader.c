/* SPDX-License-Identifier: Apache-2.0 */

#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/net/client_frame.h"

_Static_assert((int) RRC_SRV_NOT_VOTER == (int) RR_NET_ERR_NOT_VOTER &&
                   (int) RRC_SRV_NO_CANDIDATE == (int) RR_NET_ERR_NO_CANDIDATE,
               "the public error codes are the wire codes");

rrc_status_t rrc_leader_transfer(rrc_conn_t *c, const char *group, const char *host, uint16_t port,
                                 const rrc_leader_transfer_t **out)
{
	rr_net_leader_transfer_t m = {0};
	uint8_t body[RR_NET_LEADER_TRANSFER_FIXED + RR_NET_HOST_MAX + RR_NET_TOPIC_NAME_BYTES];
	uint8_t reply[RRC_REPLY_MAX];
	size_t len = 0;
	size_t rlen = 0;

	if (out != NULL) {
		*out = NULL;
	}

	if (c == NULL || group == NULL || strlen(group) > RR_NET_TOPIC_NAME_BYTES ||
	    (host != NULL && strlen(host) > RR_NET_HOST_MAX) || (host == NULL) != (port == 0)) {
		return RRC_ERR_ARG;
	}

	m.request_id = c->next_id++;
	m.port = port;
	snprintf(m.host, sizeof(m.host), "%s", host != NULL ? host : "");
	snprintf(m.group, sizeof(m.group), "%s", group);

	if (rr_net_leader_transfer_encode(&m, body, &len) != RR_OK) {
		return RRC_ERR_ARG;
	}

	rrc_status_t rc = rrci_request(c, RR_NET_FRAME_LEADER_TRANSFER, body, len,
	                               RR_NET_FRAME_LEADER_TRANSFER_OK, reply, sizeof(reply), &rlen);

	if (rc != RRC_OK) {
		return rc;
	}

	rr_net_leader_transfer_ok_t ok;

	if (rr_net_leader_transfer_ok_decode(reply, rlen, &ok) != RR_OK ||
	    ok.request_id != m.request_id) {
		return RRC_ERR_PROTOCOL;
	}

	c->result.u.transfer.node_id = ok.node_id;
	c->result.u.transfer.term = ok.term;

	if (out != NULL) {
		*out = &c->result.u.transfer;
	}

	return RRC_OK;
}
