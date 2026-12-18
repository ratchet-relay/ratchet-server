/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_CLI_CLUSTER_H
#define RR_CLI_CLUSTER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#include "ratchet/client/rr_client.h"

/* The help of command cmd, or with cmd NULL or unknown the list of commands. */
void cluster_usage(FILE *to, const char *cmd);

/* Row i of the nodes that from holds. */
typedef const rrc_node_t *(*cluster_node_fn)(const void *from, size_t i);

/* Print the nodes as a table in id order. in_group: the members of one group, indented. */
void cluster_print_nodes(cluster_node_fn at, const void *from, size_t count, bool in_group);

/* list-groups on an open connection, which a retry may replace (CLI_RETRY). Returns an exit code.
 */
int cluster_list_groups(rrc_conn_t **c);

/*
 * transfer-leader on an open connection: start the transfer, then wait at most timeout_ms for the
 * group to have a leader. host NULL and port 0 let the leader pick. A retry of the start may
 * replace the connection (CLI_RETRY). Returns an exit code.
 */
int cluster_transfer_leader(rrc_conn_t **c, const char *group, const char *host, uint16_t port,
                            uint32_t timeout_ms);

/* argv[0] is the name of the subcommand. Returns an exit code. */
int cluster_resolve_txn(int argc, char **argv);

#endif
