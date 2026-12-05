#ifndef RR_CLI_CLUSTER_H
#define RR_CLI_CLUSTER_H

#include <stddef.h>
#include <stdio.h>

#include "ratchet/client/rr_client.h"

/* Exit codes: 0 ok, 1 degraded or unknown, 2 usage error, 3 unhealthy, refused or no answer. */
#define CLUSTER_EXIT_DEGRADED 1
#define CLUSTER_EXIT_FAILED 3

void cluster_usage(FILE *to);

/* Sort the nodes by id and print them as a table, with indent before each line. */
void cluster_print_nodes(rrc_node_t *nodes, size_t count, const char *indent);

/* list-groups on an open connection. Returns an exit code. */
int cluster_list_groups(rrc_conn_t *c);

/* argv[0] is the name of the subcommand. Returns an exit code. */
int cluster_resolve_txn(int argc, char **argv);

#endif
