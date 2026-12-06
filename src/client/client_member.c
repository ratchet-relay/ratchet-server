/* SPDX-License-Identifier: Apache-2.0 */

#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/net/client_frame.h"

_Static_assert((int) RRC_SRV_MEMBER_EXISTS == (int) RR_NET_ERR_MEMBER_EXISTS &&
                   (int) RRC_SRV_NOT_MEMBER == (int) RR_NET_ERR_NOT_MEMBER &&
                   (int) RRC_SRV_NOT_CAUGHT_UP == (int) RR_NET_ERR_NOT_CAUGHT_UP &&
                   (int) RRC_SRV_MEMBER_IS_LEADER == (int) RR_NET_ERR_MEMBER_IS_LEADER &&
                   (int) RRC_SRV_MEMBER_ID_CONFLICT == (int) RR_NET_ERR_MEMBER_ID_CONFLICT &&
                   (int) RRC_SRV_MIN_VOTERS_FLOOR == (int) RR_NET_ERR_MIN_VOTERS_FLOOR &&
                   (int) RRC_SRV_MIN_VOTERS_ABOVE == (int) RR_NET_ERR_MIN_VOTERS_ABOVE &&
                   (int) RRC_SRV_TXN_GROUPS == (int) RR_NET_ERR_TXN_GROUPS &&
                   (int) RRC_SRV_GROUP_EXISTS == (int) RR_NET_ERR_GROUP_EXISTS,
               "the public error codes are the wire codes");

static rrc_status_t member_reply(rrc_conn_t *c, uint8_t type, const uint8_t *body, size_t len,
                                 uint32_t id, int32_t *node_id)
{
	uint8_t reply[RRC_REPLY_MAX];
	size_t rlen = 0;
	uint32_t got = 0;
	int32_t node = 0;

	rrc_status_t rc =
	    rrci_request(c, type, body, len, RR_NET_FRAME_MEMBER_OK, reply, sizeof(reply), &rlen);

	if (rc != RRC_OK) {
		return rc;
	}

	if (rr_net_member_ok_decode(reply, rlen, &got, &node) != RR_OK || got != id) {
		return RRC_ERR_PROTOCOL;
	}

	if (node_id != NULL) {
		*node_id = node;
	}

	return RRC_OK;
}

rrc_status_t rrc_node_add(rrc_conn_t *c, const char *host, uint16_t port, int read_only,
                          int32_t *node_id)
{
	rr_net_member_add_t m = {0};
	uint8_t body[RR_NET_MEMBER_ADD_FIXED + RR_NET_HOST_MAX];
	size_t len = 0;

	if (c == NULL || host == NULL || strlen(host) > RR_NET_HOST_MAX) {
		return RRC_ERR_ARG;
	}

	m.request_id = c->next_id++;
	m.port = port;
	m.flags = read_only != 0 ? RR_NET_MEMBER_READ_ONLY : 0;
	snprintf(m.host, sizeof(m.host), "%s", host);

	if (rr_net_member_add_encode(&m, body, &len) != RR_OK) {
		return RRC_ERR_ARG;
	}

	return member_reply(c, RR_NET_FRAME_MEMBER_ADD, body, len, m.request_id, node_id);
}

static rrc_status_t member_change(rrc_conn_t *c, uint8_t type, const char *host, uint16_t port,
                                  int32_t *node_id)
{
	rr_net_member_change_t m = {0};
	uint8_t body[RR_NET_MEMBER_CHANGE_FIXED + RR_NET_HOST_MAX];
	size_t len = 0;

	if (c == NULL || host == NULL || strlen(host) > RR_NET_HOST_MAX) {
		return RRC_ERR_ARG;
	}

	m.request_id = c->next_id++;
	m.port = port;
	snprintf(m.host, sizeof(m.host), "%s", host);

	if (rr_net_member_change_encode(&m, body, &len) != RR_OK) {
		return RRC_ERR_ARG;
	}

	return member_reply(c, type, body, len, m.request_id, node_id);
}

rrc_status_t rrc_node_promote(rrc_conn_t *c, const char *host, uint16_t port, int32_t *node_id)
{
	return member_change(c, RR_NET_FRAME_MEMBER_PROMOTE, host, port, node_id);
}

rrc_status_t rrc_node_drop(rrc_conn_t *c, const char *host, uint16_t port, int32_t *node_id)
{
	return member_change(c, RR_NET_FRAME_MEMBER_REMOVE, host, port, node_id);
}
