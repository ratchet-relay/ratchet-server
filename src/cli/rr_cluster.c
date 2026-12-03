#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cli_common.h"

/* Exit codes: 0 ok, 1 degraded or unknown, 2 usage error, 3 unhealthy, refused or no answer. */
#define CLUSTER_EXIT_DEGRADED 1
#define CLUSTER_EXIT_FAILED 3

static void usage(FILE *to)
{
	fputs(
	    "Usage: rr_cluster list-nodes [options]\n"
	    "       rr_cluster add-node [--read-only] --node=HOST:PORT [options]\n"
	    "       rr_cluster promote-node --node=HOST:PORT [options]\n"
	    "       rr_cluster drop-node --node=HOST:PORT [options]\n\n"
	    "list-nodes lists the members of the cluster and the health of each, as the node that you\n"
	    "connect to knows it. Any node answers. You need monitor or admin on \"*\".\n"
	    "A node with no recent report shows as unknown. The exit code is 0 when every node is ok,\n"
	    "1 when one is degraded or unknown, 3 when one is unhealthy or the node gives no answer,\n"
	    "2 for a usage error.\n\n"
	    "The other commands change the membership. You need admin on \"*\". The leader accepts\n"
	    "the change and answers at once: run list-nodes to see the result. They exit 0 when the\n"
	    "leader accepted the change, 3 when it refused or gave no answer, 2 for a usage error.\n"
	    "A node is named by its address HOST:PORT, as written in its certificate and in the peer\n"
	    "lines. Write an IPv6 address in brackets: [::1]:7443. The node id is a hash of the\n"
	    "address: the leader derives it and the command prints it.\n"
	    "add-node adds a node that listens at HOST:PORT. The leader makes it a voter by itself\n"
	    "once it has caught up. With --read-only it stays non-voting until promote-node. Start\n"
	    "the new node without bootstrap and with the peers of the cluster. An even number of\n"
	    "voters is less fault tolerant than the odd number below it (4 voters need 3 up, as 3\n"
	    "voters need 2).\n"
	    "promote-node makes a caught-up member a voter and clears --read-only. It refuses a node\n"
	    "that is behind: ask again later.\n"
	    "drop-node removes a member. It refuses the leader and the last voter.\n\n"
	    "Options (a value is written with =, as in --host=HOST; a short letter takes a space or\n"
	    "no space, as in -H HOST or -HHOST):\n"
	    "  -h, --help             show this text\n"
	    "  -v, --version          show the version\n"
	    "  --node=HOST:PORT       the node to add, promote or drop\n"
	    "  --read-only            add-node only: keep the node non-voting\n"
	    "  -H, --host=HOST        node to call (default 127.0.0.1)\n"
	    "  -p, --port=PORT        client port of the node (default 7443)\n"
	    "  -c, --cert=FILE        client certificate, PEM (required)\n"
	    "  -k, --key=FILE         key of the client certificate, PEM (required)\n"
	    "  -A, --ca=FILE          CA that signed the server certificates, PEM (required)\n"
	    "  -s, --server-id=ID     SPIFFE ID the server must present (default: check the chain "
		"only)\n"
	    "  -t, --timeout=SECONDS  limit for connect, read and write (default 10)\n",
	    to);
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

/*
 * HOST:PORT, or [IPv6]:PORT. The host is copied without brackets into host (RRC_NODE_HOST_MAX + 1
 * bytes). Prints the reason and returns -1 on a bad value.
 */
static int node_arg(const char *value, char *host, uint16_t *port)
{
	const char *colon = strrchr(value, ':');
	size_t len;
	uint64_t v;

	if (colon == NULL || colon == value) {
		fprintf(stderr, "rr_cluster: --node must be HOST:PORT: %s\n", value);
		return -1;
	}

	len = (size_t) (colon - value);

	if (value[0] == '[') {
		if (len < 3 || value[len - 1] != ']') {
			fprintf(stderr, "rr_cluster: --node must be [ADDRESS]:PORT: %s\n", value);
			return -1;
		}

		value++;
		len -= 2;
	} else if (memchr(value, ':', len) != NULL) {
		fprintf(stderr, "rr_cluster: an IPv6 address needs brackets in --node: %s\n", value);
		return -1;
	}

	if (len == 0 || len > RRC_NODE_HOST_MAX || memchr(value, '/', len) != NULL ||
	    memchr(value, ' ', len) != NULL || memchr(value, '[', len) != NULL ||
	    memchr(value, ']', len) != NULL) {
		fprintf(stderr, "rr_cluster: bad host in --node: %s\n", value);
		return -1;
	}

	if (cli_parse_u64(colon + 1, &v) != 0 || v < 1 || v > UINT16_MAX) {
		fprintf(stderr, "rr_cluster: bad port in --node (1 to 65535): %s\n", colon + 1);
		return -1;
	}

	memcpy(host, value, len);
	host[len] = '\0';
	*port = (uint16_t) v;
	return 0;
}

static int list_nodes(rrc_conn_t *c)
{
	rrc_node_t *nodes = NULL;
	size_t count = 0;
	int exit_code = 0;
	rrc_status_t st = rrc_node_list(c, &nodes, &count);

	if (st != RRC_OK) {
		cli_report("rr_cluster", c, st);
		return CLUSTER_EXIT_FAILED;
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
			exit_code = CLUSTER_EXIT_FAILED;
		} else if (nodes[i].state != RRC_HEALTH_OK && exit_code == 0) {
			exit_code = CLUSTER_EXIT_DEGRADED;
		}
	}

	rrc_node_free(nodes);
	return exit_code;
}

static int change_node(rrc_conn_t *c, command_t cmd, const char *host, uint16_t port, int read_only)
{
	int32_t node_id = 0;
	rrc_status_t st;

	if (cmd == CMD_ADD) {
		st = rrc_node_add(c, host, port, read_only, &node_id);
	} else if (cmd == CMD_PROMOTE) {
		st = rrc_node_promote(c, host, port, &node_id);
	} else {
		st = rrc_node_drop(c, host, port, &node_id);
	}

	if (st != RRC_OK) {
		cli_report("rr_cluster", c, st);
		return CLUSTER_EXIT_FAILED;
	}

	printf("rr_cluster: the leader accepted the change for %s:%u (node id %d); run list-nodes "
	       "to see the result\n",
	       host, (unsigned) port, (int) node_id);
	return 0;
}

static int parse_command(const char *name, command_t *cmd)
{
	if (strcmp(name, "list-nodes") == 0) {
		*cmd = CMD_LIST;
	} else if (strcmp(name, "add-node") == 0) {
		*cmd = CMD_ADD;
	} else if (strcmp(name, "promote-node") == 0) {
		*cmd = CMD_PROMOTE;
	} else if (strcmp(name, "drop-node") == 0) {
		*cmd = CMD_DROP;
	} else {
		return -1;
	}

	return 0;
}

int main(int argc, char **argv)
{
	enum { OPT_READ_ONLY = CLI_OPT_FIRST_FREE, OPT_NODE };
	static const struct option longopts[] = {{"help", no_argument, NULL, 'h'},
	                                         {"read-only", no_argument, NULL, OPT_READ_ONLY},
	                                         {"node", required_argument, NULL, OPT_NODE},
	                                         CLI_COMMON_LONG_OPTIONS,
	                                         {NULL, 0, NULL, 0}};
	cli_conn_opts_t conn;
	rrc_conn_t *c = NULL;
	command_t cmd;
	char node_host[RRC_NODE_HOST_MAX + 1] = {0};
	uint16_t node_port = 0;
	const char *node_text = NULL;
	int read_only = 0;
	int code;
	int exit_code;

	if (argc == 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
		usage(stdout);
		return CLI_EXIT_OK;
	}

	if (argc == 2 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-v") == 0)) {
		cli_print_version("rr_cluster");
		return CLI_EXIT_OK;
	}

	if (argc < 2 || parse_command(argv[1], &cmd) != 0) {
		usage(stderr);
		return CLI_EXIT_USAGE;
	}

	argc--;
	argv++;
	cli_conn_opts_init(&conn);

	if (cli_args_check("rr_cluster", argc, argv, longopts) != CLI_EXIT_OK) {
		return CLI_EXIT_USAGE;
	}

	while ((code = cli_getopt(argc, argv, "", longopts)) != -1) {
		int taken = cli_conn_opts_take(&conn, code, optarg);

		if (taken < 0) {
			fprintf(stderr, "rr_cluster: bad value for --%s: %s\n", cli_option_name(longopts, code),
			        optarg);
			return CLI_EXIT_USAGE;
		}

		if (taken > 0) {
			continue;
		}

		if (code == 'h') {
			usage(stdout);
			return CLI_EXIT_OK;
		}

		if (code == CLI_OPT_VERSION) {
			cli_print_version("rr_cluster");
			return CLI_EXIT_OK;
		}

		if (code == OPT_READ_ONLY && cmd == CMD_ADD) {
			read_only = 1;
		} else if (code == OPT_NODE && cmd != CMD_LIST) {
			node_text = optarg;
		} else {
			usage(stderr);
			return CLI_EXIT_USAGE;
		}
	}

	if (argc - optind != 0) {
		usage(stderr);
		return CLI_EXIT_USAGE;
	}

	if (cmd != CMD_LIST) {
		if (node_text == NULL) {
			fprintf(stderr, "rr_cluster: --node=HOST:PORT is required\n");
			return CLI_EXIT_USAGE;
		}

		if (node_arg(node_text, node_host, &node_port) != 0) {
			return CLI_EXIT_USAGE;
		}
	}

	code = cli_connect("rr_cluster", &conn, &c);

	if (code != CLI_EXIT_OK) {
		return code == CLI_EXIT_USAGE ? CLI_EXIT_USAGE : CLUSTER_EXIT_FAILED;
	}

	exit_code =
	    cmd == CMD_LIST ? list_nodes(c) : change_node(c, cmd, node_host, node_port, read_only);
	rrc_close(c);
	return exit_code;
}
