#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cli_common.h"

/* Exit codes follow the worst state, as rr_health does: 0 ok, 1 degraded or unknown, 2 unhealthy.
 */
#define NODE_EXIT_UNHEALTHY 2
#define NODE_EXIT_USAGE 64

static void usage(FILE *to)
{
	fputs(
	    "Usage: rr_node list-nodes [options]\n\n"
	    "List the members of the cluster and the health of each, as the node that you connect\n"
	    "to knows it. Any node answers. You need monitor or admin on \"*\".\n"
	    "A node with no recent report shows as unknown. The exit code is 0 when every node is ok,\n"
	    "1 when one is degraded or unknown, 2 when one is unhealthy or the node gives no answer,\n"
	    "64 for a usage error.\n\n"
	    "  -h, --help              show this text\n\n",
	    to);

	if (to == stderr) {
		cli_conn_opts_usage();
	} else {
		fputs("Connection options:\n"
		      "  --host HOST --port PORT --cert FILE --key FILE --ca FILE\n"
		      "  --server-id ID --timeout SECONDS\n",
		      to);
	}
}

static int by_id(const void *a, const void *b)
{
	int32_t x = ((const rrc_node_t *) a)->id;
	int32_t y = ((const rrc_node_t *) b)->id;

	return (x > y) - (x < y);
}

static const char *state_name(int state)
{
	switch (state) {
		case RRC_HEALTH_OK:
			return "ok";
		case RRC_HEALTH_DEGRADED:
			return "degraded";
		case RRC_HEALTH_UNHEALTHY:
			return "unhealthy";
		default:
			return "unknown";
	}
}

static void reasons_text(uint32_t reasons, char *out, size_t cap)
{
	size_t used = 0;

	out[0] = '\0';

	if ((reasons & RRC_HEALTH_EXT_MISSING) != 0) {
		used += (size_t) snprintf(out + used, cap - used, "extension missing");
	}

	if ((reasons & RRC_HEALTH_APPLY_STOPPED) != 0 && used < cap) {
		snprintf(out + used, cap - used, "%sapply stopped", used > 0 ? ", " : "");
	}

	if (out[0] == '\0') {
		snprintf(out, cap, "-");
	}
}

int main(int argc, char **argv)
{
	static const struct option longopts[] = {
	    {"help", no_argument, NULL, 'h'}, CLI_COMMON_LONG_OPTIONS, {NULL, 0, NULL, 0}};
	cli_conn_opts_t conn;
	rrc_conn_t *c = NULL;
	rrc_node_t *nodes = NULL;
	size_t count = 0;
	int code;
	int exit_code = 0;

	if (argc < 2 || strcmp(argv[1], "list-nodes") != 0) {
		if (argc == 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
			usage(stdout);
			return CLI_EXIT_OK;
		}

		usage(stderr);
		return NODE_EXIT_USAGE;
	}

	argc--;
	argv++;
	cli_conn_opts_init(&conn);

	while ((code = getopt_long(argc, argv, "h", longopts, NULL)) != -1) {
		int taken = cli_conn_opts_take(&conn, code, optarg);

		if (taken < 0) {
			fprintf(stderr, "rr_node: bad value for --%s: %s\n", cli_option_name(longopts, code),
			        optarg);
			return NODE_EXIT_USAGE;
		}

		if (taken == 0 && code == 'h') {
			usage(stdout);
			return CLI_EXIT_OK;
		}

		if (taken == 0) {
			usage(stderr);
			return NODE_EXIT_USAGE;
		}
	}

	if (optind != argc) {
		usage(stderr);
		return NODE_EXIT_USAGE;
	}

	if (cli_connect("rr_node", &conn, &c) != CLI_EXIT_OK) {
		return NODE_EXIT_UNHEALTHY;
	}

	rrc_status_t st = rrc_node_list(c, &nodes, &count);

	if (st != RRC_OK) {
		cli_report("rr_node", c, st);
		rrc_close(c);
		return NODE_EXIT_UNHEALTHY;
	}

	qsort(nodes, count, sizeof(*nodes), by_id);
	printf("%-6s %-9s %-9s %-24s %-10s %s\n", "ID", "ROLE", "VOTING", "ADDRESS", "HEALTH",
	       "REASONS");

	for (size_t i = 0; i < count; i++) {
		char addr[RRC_NODE_HOST_MAX + 16];
		char why[64];

		if (nodes[i].port != 0) {
			snprintf(addr, sizeof(addr), "%s:%u", nodes[i].host, (unsigned) nodes[i].port);
		} else {
			snprintf(addr, sizeof(addr), "%s", nodes[i].self ? "(this node)" : "-");
		}

		reasons_text(nodes[i].reasons, why, sizeof(why));
		printf("%-6d %-9s %-9s %-24s %-10s %s\n", (int) nodes[i].id,
		       nodes[i].leader ? "leader" : "follower",
		       nodes[i].voting ? "yes" : (nodes[i].read_only ? "read-only" : "no"), addr,
		       state_name(nodes[i].state), why);

		if (nodes[i].state == RRC_HEALTH_UNHEALTHY) {
			exit_code = NODE_EXIT_UNHEALTHY;
		} else if (nodes[i].state != RRC_HEALTH_OK && exit_code == 0) {
			exit_code = 1;
		}
	}

	rrc_node_free(nodes);
	rrc_close(c);
	return exit_code;
}
