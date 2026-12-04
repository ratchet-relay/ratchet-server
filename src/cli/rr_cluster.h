#ifndef RR_CLI_CLUSTER_H
#define RR_CLI_CLUSTER_H

#include <stdio.h>

/* Exit codes: 0 ok, 1 degraded or unknown, 2 usage error, 3 unhealthy, refused or no answer. */
#define CLUSTER_EXIT_DEGRADED 1
#define CLUSTER_EXIT_FAILED 3

void cluster_usage(FILE *to);

/* argv[0] is the name of the subcommand. Returns an exit code. */
int cluster_resolve_txn(int argc, char **argv);

#endif
