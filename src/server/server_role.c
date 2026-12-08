/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/log.h"
#include "ratchet/net/node_address.h"
#include "server_state_internal.h"

/* Number of problems found; each one logs a single ERROR line that names the setting and value. */
static unsigned check_clustered(const struct rr_server *srv)
{
	const rr_global_config_t *g = &srv->cfg.global;
	unsigned problems = 0;
	char host[RR_NODE_HOST_MAX + 1];
	uint16_t port;

	if (g->tls_cert_path[0] == '\0') {
		RR_LOG_ERROR("a clustered node needs a node certificate (tls_cert = )");
		problems++;
	} else {
		rr_status_t st = rr_net_cert_node_address(g->tls_cert_path, host, &port);

		if (st != RR_OK) {
			RR_LOG_ERROR("the node certificate must carry one URI SAN "
			             "spiffe://<domain>/node/<host>:<port>, status %d (tls_cert = %s)",
			             (int) st, g->tls_cert_path);
			problems++;
		}
	}

	return problems;
}

rr_status_t rr_server_check_role(struct rr_server *srv)
{
	rr_global_config_t *g = &srv->cfg.global;

	switch (g->server_role) {
		case RR_ROLE_STANDALONE:
			if (srv->cluster.replay.meta.member_count > 1) {
				RR_LOG_ERROR("the saved state is a cluster of %u nodes, but this node is "
				             "standalone (server_role = %s)",
				             (unsigned) srv->cluster.replay.meta.member_count,
				             rr_server_role_name(g->server_role));
				return RR_ERR_INVALID;
			}

			return RR_OK;
		case RR_ROLE_CLUSTERED:
			return check_clustered(srv) == 0 ? RR_OK : RR_ERR_INVALID;
		case RR_ROLE_READ_REPLICA:
			RR_LOG_ERROR("the read replica role is not supported yet (server_role = %s)",
			             rr_server_role_name(g->server_role));
			return RR_ERR_INVALID;
		default:
			return RR_ERR_INVALID;
	}
}
