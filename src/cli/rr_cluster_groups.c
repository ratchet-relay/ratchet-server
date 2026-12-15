/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>

#include "cli_common.h"
#include "rr_cluster.h"

static void print_group(rrc_group_t *g)
{
	char leader[RRC_NODE_HOST_MAX + 16];
	char topics[32] = "";
	char txlog[48];

	if (g->leader_port != 0) {
		snprintf(leader, sizeof(leader), "%s:%u", g->leader_host, (unsigned) g->leader_port);
	} else if (g->leader_id != 0) {
		snprintf(leader, sizeof(leader), "node id %d", (int) g->leader_id);
	} else {
		snprintf(leader, sizeof(leader), "unknown");
	}

	if (!g->is_cluster) {
		snprintf(topics, sizeof(topics), ", %u topic%s", (unsigned) g->topic_count,
		         g->topic_count == 1 ? "" : "s");
	}

	if (g->hosted) {
		char size[32];

		cli_format_size(g->txlog_bytes, size, sizeof(size));
		snprintf(txlog, sizeof(txlog), "txlog %s", size);
	} else {
		snprintf(txlog, sizeof(txlog), g->degraded ? "not open on this node" : "not on this node");
	}

	printf("group %s: leader %s%s, %s, %s%s\n", g->name, leader, topics, txlog,
	       g->degraded ? "degraded" : "ok", g->transferring ? ", leader transfer running" : "");

	if (g->member_count > 0) {
		cluster_print_nodes(g->members, g->member_count, true);
	}
}

int cluster_list_groups(rrc_conn_t **c)
{
	rrc_group_t *groups = NULL;
	size_t count = 0;
	int exit_code = 0;
	rrc_status_t st = RRC_OK;

	CLI_RETRY(st, *c, rrc_group_list(*c, &groups, &count));

	if (st != RRC_OK) {
		return cli_report("rr_cluster", *c, st);
	}

	for (size_t i = 0; i < count; i++) {
		if (i > 0) {
			printf("\n");
		}

		print_group(&groups[i]);

		if (groups[i].degraded) {
			exit_code = CLI_EXIT_DEGRADED;
		}
	}

	rrc_group_free(groups);
	return exit_code;
}
