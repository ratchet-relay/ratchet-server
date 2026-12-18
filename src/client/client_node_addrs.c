/* SPDX-License-Identifier: Apache-2.0 */

#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/core/mem.h"

_Static_assert(RRC_NODE_ADDRS_MAX == RRC_FOUND_NODES_MAX &&
                   RRC_NODE_ADDRS_MAX == RRC_CONSUMER_NODES_MAX,
               "one address list serves a founding and a consumer");

rrc_status_t rrc_node_addrs_new(rrc_node_addrs_t **out)
{
	if (out == NULL) {
		return RRC_ERR_ARG;
	}

	*out = RR_NEW(RR_MEM_CLIENT, rrc_node_addrs_t);
	return *out != NULL ? RRC_OK : RRC_ERR_NOMEM;
}

void rrc_node_addrs_free(rrc_node_addrs_t *addrs)
{
	rr_free(addrs);
}

rrc_status_t rrc_node_addrs_add(rrc_node_addrs_t *addrs, const char *host, uint16_t port)
{
	if (addrs == NULL || host == NULL || addrs->count >= RRC_NODE_ADDRS_MAX) {
		return RRC_ERR_ARG;
	}

	size_t len = strnlen(host, RRC_NODE_HOST_MAX + 1u);

	if (!rr_net_member_address_valid(host, len, port)) {
		return RRC_ERR_ARG;
	}

	for (size_t i = 0; i < addrs->count; i++) {
		if (addrs->addr[i].port == port && strcmp(addrs->addr[i].host, host) == 0) {
			return RRC_ERR_ARG;
		}
	}

	rrci_addr_t *a = &addrs->addr[addrs->count++];

	a->port = port;
	snprintf(a->host, sizeof(a->host), "%s", host);
	return RRC_OK;
}
