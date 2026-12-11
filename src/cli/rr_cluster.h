/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_CLI_CLUSTER_H
#define RR_CLI_CLUSTER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#include "ratchet/client/rr_client.h"

/* Exit codes: 0 ok, 1 degraded or unknown, 2 usage error, 3 unhealthy, refused or no answer. */
#define CLUSTER_EXIT_DEGRADED 1
#define CLUSTER_EXIT_FAILED 3

void cluster_usage(FILE *to);

/* Sort the nodes by id and print them as a table. in_group: the members of one group, indented. */
void cluster_print_nodes(rrc_node_t *nodes, size_t count, bool in_group);

/* list-groups on an open connection. Returns an exit code. */
int cluster_list_groups(rrc_conn_t *c);

/*
 * transfer-leader on an open connection: start the transfer, then wait at most timeout_ms for the
 * group to have a leader. host NULL and port 0 let the leader pick. Returns an exit code.
 */
int cluster_transfer_leader(rrc_conn_t *c, const char *group, const char *host, uint16_t port,
                            uint32_t timeout_ms);

/* argv[0] is the name of the subcommand. Returns an exit code. */
int cluster_resolve_txn(int argc, char **argv);

#endif
