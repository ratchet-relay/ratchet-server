/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>

#include "cli_common.h"
#include "rr_cluster.h"

static int report_refusal(rrc_conn_t *c, rrc_status_t st, const char *group)
{
	if (st == RRC_ERR_SERVER && rrc_last_server_error(c) == RRC_SRV_NOT_FOUND) {
		fprintf(stderr, "rr_cluster: transfer-leader refused: there is no group %s\n", group);
	} else if (st == RRC_ERR_SERVER && rrc_last_server_error(c) == RRC_SRV_NOT_CAUGHT_UP) {
		fprintf(stderr,
		        "rr_cluster: transfer-leader refused: the node has no ok health report or lacks "
		        "committed entries; run list-groups and ask again later\n");
	} else {
		return cli_report("rr_cluster", c, st);
	}

	return CLI_EXIT_FAIL;
}

int cluster_transfer_leader(rrc_conn_t **cp, const char *group, const char *host, uint16_t port,
                            uint32_t timeout_ms)
{
	const rrc_leader_transfer_t *t = NULL;
	int32_t leader = 0;
	rrc_status_t st = RRC_OK;

	CLI_RETRY(st, *cp, rrc_leader_transfer(*cp, group, host, port, &t));

	rrc_conn_t *c = *cp;

	if (st != RRC_OK) {
		return report_refusal(c, st, group);
	}

	int32_t target = t->node_id;

	printf("rr_cluster: the leader of group %s moves to node id %d\n", group, (int) target);
	st = rrc_group_wait_leader(c, group, target, timeout_ms, &leader);

	if (st == RRC_ERR_TIMEOUT) {
		fprintf(stderr,
		        "rr_cluster: no new leader of group %s within %u ms (-t); run list-groups to see "
		        "it\n",
		        group, (unsigned) timeout_ms);
		return CLI_EXIT_NOT_FINISHED;
	}

	if (st != RRC_OK) {
		return cli_report("rr_cluster", c, st);
	}

	if (leader != target) {
		fprintf(stderr,
		        "rr_cluster: the transfer of group %s did not finish: node id %d leads; ask "
		        "again\n",
		        group, (int) leader);
		return CLI_EXIT_FAIL;
	}

	printf("rr_cluster: node id %d leads group %s\n", (int) leader, group);
	return 0;
}
