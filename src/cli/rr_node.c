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
	    "Usage: rr_node list-nodes [options]\n"
	    "       rr_node add-node [--read-only] [options] HOST PORT\n"
	    "       rr_node promote-node [options] HOST PORT\n"
	    "       rr_node drop-node [options] HOST PORT\n\n"
	    "list-nodes lists the members of the cluster and the health of each, as the node that you\n"
	    "connect to knows it. Any node answers. You need monitor or admin on \"*\".\n"
	    "A node with no recent report shows as unknown. The exit code is 0 when every node is ok,\n"
	    "1 when one is degraded or unknown, 2 when one is unhealthy or the node gives no answer,\n"
	    "64 for a usage error.\n\n"
	    "The other commands change the membership. You need admin on \"*\". The leader accepts\n"
	    "the change and answers at once: run list-nodes to see the result. They exit 0 when the\n"
	    "leader accepted the change, 2 when it refused or gave no answer, 64 for a usage error.\n"
	    "A node is named by its address HOST PORT, as written in its certificate and in the peer\n"
	    "lines (an IPv6 address has no brackets). The node id is a hash of the address: the\n"
	    "leader derives it and the command prints it.\n"
	    "add-node adds a node that listens at HOST:PORT. The leader makes it a voter by itself\n"
	    "once it has caught up. With --read-only it stays non-voting until promote-node. Start\n"
	    "the new node without bootstrap and with the peers of the cluster. An even number of\n"
	    "voters is less fault tolerant than the odd number below it (4 voters need 3 up, as 3\n"
	    "voters need 2).\n"
	    "promote-node makes a caught-up member a voter and clears --read-only. It refuses a node\n"
	    "that is behind: ask again later.\n"
	    "drop-node removes a member. It refuses the leader and the last voter.\n\n"
	    "  -h, --help              show this text\n"
	    "  --read-only             add-node only: keep the node non-voting\n\n",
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

typedef enum { CMD_LIST, CMD_ADD, CMD_PROMOTE, CMD_DROP } command_t;

/* A host as written in the certificate and the peer lines: an IPv6 address has no brackets. */
static int host_arg(const char *s)
{
	size_t len = strlen(s);

	if (len == 0 || len > RRC_NODE_HOST_MAX || strpbrk(s, "[]/ ") != NULL) {
		fprintf(stderr, "rr_node: bad host: %s\n", s);
		return -1;
	}

	return 0;
}

static int port_arg(const char *s, uint16_t *out)
{
	uint64_t v;

	if (cli_parse_u64(s, &v) != 0 || v < 1 || v > UINT16_MAX) {
		fprintf(stderr, "rr_node: bad port: %s\n", s);
		return -1;
	}

	*out = (uint16_t) v;
	return 0;
}

static int list_nodes(rrc_conn_t *c)
{
	rrc_node_t *nodes = NULL;
	size_t count = 0;
	int exit_code = 0;
	rrc_status_t st = rrc_node_list(c, &nodes, &count);

	if (st != RRC_OK) {
		cli_report("rr_node", c, st);
		return NODE_EXIT_UNHEALTHY;
	}

	qsort(nodes, count, sizeof(*nodes), by_id);
	printf("%-24s %-9s %-10s %-10s %-11s %s\n", "ADDRESS", "ROLE", "VOTING", "HEALTH", "ID",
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
		printf("%-24s %-9s %-10s %-10s %-11d %s\n", addr, nodes[i].leader ? "leader" : "follower",
		       nodes[i].voting ? "yes" : (nodes[i].read_only ? "read-only" : "no"),
		       state_name(nodes[i].state), (int) nodes[i].id, why);

		if (nodes[i].state == RRC_HEALTH_UNHEALTHY) {
			exit_code = NODE_EXIT_UNHEALTHY;
		} else if (nodes[i].state != RRC_HEALTH_OK && exit_code == 0) {
			exit_code = 1;
		}
	}

	rrc_node_free(nodes);
	return exit_code;
}

int main(int argc, char **argv)
{
	enum { OPT_READ_ONLY = CLI_OPT_FIRST_FREE };
	static const struct option longopts[] = {{"help", no_argument, NULL, 'h'},
	                                         {"read-only", no_argument, NULL, OPT_READ_ONLY},
	                                         CLI_COMMON_LONG_OPTIONS,
	                                         {NULL, 0, NULL, 0}};
	cli_conn_opts_t conn;
	rrc_conn_t *c = NULL;
	command_t cmd;
	int32_t node_id = 0;
	uint16_t port = 0;
	const char *host = NULL;
	int read_only = 0;
	int need_args;
	int code;
	int exit_code;

	if (argc == 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
		usage(stdout);
		return CLI_EXIT_OK;
	}

	if (argc < 2) {
		usage(stderr);
		return NODE_EXIT_USAGE;
	}

	if (strcmp(argv[1], "list-nodes") == 0) {
		cmd = CMD_LIST;
		need_args = 0;
	} else if (strcmp(argv[1], "add-node") == 0) {
		cmd = CMD_ADD;
		need_args = 2;
	} else if (strcmp(argv[1], "promote-node") == 0) {
		cmd = CMD_PROMOTE;
		need_args = 2;
	} else if (strcmp(argv[1], "drop-node") == 0) {
		cmd = CMD_DROP;
		need_args = 2;
	} else {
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

		if (taken == 0 && code == OPT_READ_ONLY && cmd == CMD_ADD) {
			read_only = 1;
		} else if (taken == 0) {
			usage(stderr);
			return NODE_EXIT_USAGE;
		}
	}

	if (argc - optind != need_args) {
		usage(stderr);
		return NODE_EXIT_USAGE;
	}

	if (cmd != CMD_LIST) {
		host = argv[optind];

		if (host_arg(host) != 0 || port_arg(argv[optind + 1], &port) != 0) {
			return NODE_EXIT_USAGE;
		}
	}

	if (cli_connect("rr_node", &conn, &c) != CLI_EXIT_OK) {
		return NODE_EXIT_UNHEALTHY;
	}

	if (cmd == CMD_LIST) {
		exit_code = list_nodes(c);
	} else {
		rrc_status_t st;

		if (cmd == CMD_ADD) {
			st = rrc_node_add(c, host, port, read_only, &node_id);
		} else if (cmd == CMD_PROMOTE) {
			st = rrc_node_promote(c, host, port, &node_id);
		} else {
			st = rrc_node_drop(c, host, port, &node_id);
		}

		if (st == RRC_OK) {
			printf("rr_node: the leader accepted the change for %s:%u (node id %d); run list-nodes "
			       "to see the result\n",
			       host, (unsigned) port, (int) node_id);
			exit_code = 0;
		} else {
			cli_report("rr_node", c, st);
			exit_code = NODE_EXIT_UNHEALTHY;
		}
	}

	rrc_close(c);
	return exit_code;
}
