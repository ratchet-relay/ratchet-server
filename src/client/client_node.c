#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/client_frame.h"

_Static_assert(RRC_HEALTH_UNKNOWN == (int) RR_NET_NODE_STATE_UNKNOWN &&
                   RRC_NODE_HOST_MAX == RR_NET_NODE_HOST_MAX &&
                   RRC_NODE_REPORT_NONE == RR_NET_NODE_AGE_NONE,
               "the public node values are the wire values");

rrc_status_t rrc_node_list(rrc_conn_t *c, rrc_node_t **nodes, size_t *count)
{
	uint8_t body[RR_NET_NODE_LIST_BYTES];
	uint8_t reply[RR_NET_NODE_LIST_OK_MAX];
	size_t rlen = 0;
	rr_net_node_list_ok_t ok;

	if (c == NULL || nodes == NULL || count == NULL) {
		return RRC_ERR_ARG;
	}

	rr_net_node_list_encode(c->next_id++, body);

	rrc_status_t rc = rrci_request(c, RR_NET_FRAME_NODE_LIST, body, sizeof(body),
	                               RR_NET_FRAME_NODE_LIST_OK, reply, sizeof(reply), &rlen);

	if (rc != RRC_OK) {
		return rc;
	}

	if (rr_net_node_list_ok_decode(reply, rlen, &ok) != RR_OK) {
		return RRC_ERR_PROTOCOL;
	}

	*nodes = NULL;
	*count = ok.count;

	if (ok.count == 0) {
		return RRC_OK;
	}

	rrc_node_t *out = rr_zalloc(RR_MEM_CLIENT, ok.count, sizeof(*out));

	if (out == NULL) {
		return RRC_ERR_NOMEM;
	}

	for (uint32_t i = 0; i < ok.count; i++) {
		const rr_net_node_row_t *r = &ok.rows[i];

		out[i].id = r->id;
		out[i].voting = (r->flags & RR_NET_NODE_VOTING) != 0;
		out[i].leader = (r->flags & RR_NET_NODE_LEADER) != 0;
		out[i].self = (r->flags & RR_NET_NODE_SELF) != 0;
		out[i].read_only = (r->flags & RR_NET_NODE_READ_ONLY) != 0;
		out[i].state = r->state;
		out[i].reasons = r->reasons;
		out[i].report_age_ms = r->age_ms;
		out[i].port = r->port;
		memcpy(out[i].host, r->host, sizeof(out[i].host));
	}

	*nodes = out;
	return RRC_OK;
}

void rrc_node_free(rrc_node_t *nodes)
{
	rr_free(nodes);
}
