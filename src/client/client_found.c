/* SPDX-License-Identifier: Apache-2.0 */

#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/net/client_frame.h"

_Static_assert((int) RRC_SRV_FORMING == (int) RR_NET_ERR_FORMING &&
                   (int) RRC_SRV_NOT_FORMING == (int) RR_NET_ERR_NOT_FORMING &&
                   (int) RRC_SRV_FOUNDED == (int) RR_NET_ERR_FOUNDED &&
                   (int) RRC_SRV_SELF_NOT_IN_LIST == (int) RR_NET_ERR_SELF_NOT_IN_LIST &&
                   (int) RRC_SRV_FOUND_MISMATCH == (int) RR_NET_ERR_FOUND_MISMATCH &&
                   RRC_FOUND_NODES_MIN == RR_NET_FOUND_NODES_MIN &&
                   RRC_FOUND_NODES_MAX == RR_NET_FOUND_NODES_MAX,
               "the public founding values are the wire values");

static rrc_status_t found_reply(rrc_conn_t *c, uint8_t type, const uint8_t *body, size_t len,
                                uint32_t id)
{
	uint8_t reply[RRC_REPLY_MAX];
	size_t rlen = 0;
	uint32_t got = 0;
	rrc_status_t rc =
	    rrci_request(c, type, body, len, RR_NET_FRAME_FOUND_OK, reply, sizeof(reply), &rlen);

	if (rc != RRC_OK) {
		return rc;
	}

	if (rr_net_found_id_decode(reply, rlen, &got) != RR_OK || got != id) {
		return RRC_ERR_PROTOCOL;
	}

	return RRC_OK;
}

rrc_status_t rrc_found_prepare(rrc_conn_t *c, unsigned voters, const rrc_found_settings_t *settings,
                               const rrc_node_addrs_t *nodes, uint32_t *digest)
{
	if (settings != NULL && settings->values.min_voters > voters) {
		return RRC_ERR_ARG;
	}

	return rrci_found_prepare(c, voters, settings, nodes, digest);
}

rrc_status_t rrci_found_prepare(rrc_conn_t *c, unsigned voters,
                                const rrc_found_settings_t *settings, const rrc_node_addrs_t *nodes,
                                uint32_t *digest)
{
	rr_net_found_prepare_t m = {0};
	uint8_t body[RR_NET_FOUND_PREPARE_MAX];
	size_t len = 0;

	if (c == NULL || settings == NULL || nodes == NULL || digest == NULL ||
	    nodes->count < RRC_FOUND_NODES_MIN || voters > nodes->count) {
		return RRC_ERR_ARG;
	}

	m.request_id = c->next_id++;
	m.voters = (uint8_t) voters;
	m.count = (uint8_t) nodes->count;
	m.settings = settings->values;

	for (size_t i = 0; i < nodes->count; i++) {
		m.nodes[i].port = nodes->addr[i].port;
		snprintf(m.nodes[i].host, sizeof(m.nodes[i].host), "%s", nodes->addr[i].host);
	}

	if (rr_net_found_prepare_encode(&m, body, &len) != RR_OK) {
		return RRC_ERR_ARG;
	}

	rrc_status_t rc = found_reply(c, RR_NET_FRAME_FOUND_PREPARE, body, len, m.request_id);

	if (rc == RRC_OK) {
		*digest = rr_net_found_digest(body, len);
	}

	return rc;
}

rrc_status_t rrc_found_commit(rrc_conn_t *c, uint32_t digest)
{
	uint8_t body[RR_NET_FOUND_COMMIT_BYTES];
	uint32_t id;

	if (c == NULL) {
		return RRC_ERR_ARG;
	}

	id = c->next_id++;
	rr_net_found_commit_encode(id, digest, body);
	return found_reply(c, RR_NET_FRAME_FOUND_COMMIT, body, sizeof(body), id);
}

rrc_status_t rrc_found_abort(rrc_conn_t *c)
{
	uint8_t body[RR_NET_FOUND_ID_BYTES];
	uint32_t id;

	if (c == NULL) {
		return RRC_ERR_ARG;
	}

	id = c->next_id++;
	rr_net_found_id_encode(id, body);
	return found_reply(c, RR_NET_FRAME_FOUND_ABORT, body, sizeof(body), id);
}
