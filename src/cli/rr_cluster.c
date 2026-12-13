/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cli_common.h"
#include "rr_cluster.h"

void cluster_usage(FILE *to)
{
	fputs(
	    "Usage: rr_cluster start-cluster --node=HOST:PORT --node=HOST:PORT --node=HOST:PORT ...\n"
	    "                              [--voters=3|5] [--healthy-wait=SECONDS]\n"
	    "                              [--max-frame-bytes=SIZE] [--max-inflight-appends=N]\n"
	    "                              [--min-voters=N] [--max-groups=N] [options]\n"
	    "       rr_cluster list-nodes [options]\n"
	    "       rr_cluster list-groups [options]\n"
	    "       rr_cluster show-settings [options]\n"
	    "       rr_cluster set-setting (--max-frame-bytes=SIZE | --max-inflight-appends=N |\n"
	    "                              --min-voters=N | --max-groups=N) [options]\n"
	    "       rr_cluster add-node [--read-only] --node=HOST:PORT [options]\n"
	    "       rr_cluster promote-node --node=HOST:PORT [options]\n"
	    "       rr_cluster drop-node --node=HOST:PORT [options]\n"
	    "       rr_cluster transfer-leader --group=NAME [--node=HOST:PORT] [options]\n"
	    "       rr_cluster resolve-txn --id=GROUP:INDEX --abort [--force] [options]\n\n"
	    "start-cluster founds a cluster. Name every node with --node (3 to 16 nodes). Each node\n"
	    "must be forming: it has no saved member list. You need admin on \"*\" on every node. The\n"
	    "first --voters nodes become voters (3 or 5, default 3) and the others learners. The tool\n"
	    "connects to every node itself, so --host and --port do not apply. It asks every node to\n"
	    "hold the list. When every node agrees it tells every node to save the list and start as\n"
	    "a member. Any refusal before that leaves every node forming, with nothing saved. After\n"
	    "that the tool waits for the leader to list every node with a health report, up to\n"
	    "--healthy-wait seconds (1 to 3600, default 60). A founding that fails after the commit\n"
	    "wipes nothing: stop the nodes, wipe their data folders and run start-cluster again.\n"
	    "The settings that every node must share are set here and saved by every node: they are\n"
	    "not in rr.conf. The tool prints the values that the cluster got.\n"
	    "The exit code is 0 when the cluster is healthy, 1 when a node refused, 3 when a node\n"
	    "gave no answer before the commit, 4 when the nodes committed but the wait ended first.\n\n"
	    "list-nodes lists the members of the cluster and the health of each, as the node that you\n"
	    "connect to knows it. Any node answers. You need monitor or admin on \"*\".\n"
	    "A node with no recent report shows as unknown. A node with the reason \"a group not\n"
	    "open\" serves its other groups: list-groups shows the group. The exit code is 0 when\n"
	    "every node is ok, 6 when one is degraded or unknown, 7 when one is unhealthy. The leader\n"
	    "role is the leader of the cluster group.\n\n"
	    "list-groups lists the groups: the cluster group, the default group, then the others\n"
	    "in the order they were made. Each group shows its leader, its topics, the size of its\n"
	    "log on the node that you connect to (an upper bound), and its members. A group is\n"
	    "degraded when a voter is unhealthy, has no recent report or reported the group as not\n"
	    "open on it, or no leader is known. A node that does not have the group open shows no\n"
	    "members for it: ask a node that does.\n"
	    "Any node answers. You need monitor or admin on \"*\". The exit code is 0 when no group\n"
	    "is degraded, 6 when one is.\n\n"
	    "show-settings prints the cluster-wide settings in use on the node that you connect to.\n"
	    "You need monitor or admin on \"*\".\n\n"
	    "set-setting changes one cluster-wide setting: give exactly one of the four options. The\n"
	    "leader saves the change in its log and every node applies it. You need admin on \"*\". "
	    "It\n"
	    "exits 0 when the leader accepted the change (run show-settings to see it), 1 when it\n"
	    "refused. --max-inflight-appends, --min-voters and --max-groups act at once.\n"
	    "--max-frame-bytes is saved at once but each node uses it\n"
	    "after its next restart: the tool says so.\n\n",
	    to);
	fputs(
	    "The other commands change the membership. You need admin on \"*\". The leader accepts\n"
	    "the change and answers at once: run list-nodes to see the result. They exit 0 when the\n"
	    "leader accepted the change, 1 when it refused.\n"
	    "A node is named by its address HOST:PORT, as written in its certificate and in the peer\n"
	    "lines. Write an IPv6 address in brackets: [::1]:7443. The node id is a hash of the\n"
	    "address: the leader derives it and the command prints it.\n"
	    "add-node adds a node that listens at HOST:PORT. The leader makes it a voter by itself\n"
	    "once it has caught up. With --read-only it stays non-voting until promote-node. The new\n"
	    "node must be forming (no saved member list). The tool first gives it the member list of\n"
	    "the cluster (2 or more voters), and the node saves it and starts as a member. If the\n"
	    "leader then refuses the node, the node keeps that list: wipe its data folder to use\n"
	    "it again. An even number of voters is less fault tolerant than the odd number below it\n"
	    "(4 voters need 3 up, as 3 voters need 2).\n"
	    "promote-node makes a caught-up member a voter and clears --read-only. It refuses a node\n"
	    "that is behind: ask again later.\n"
	    "drop-node removes a member. It refuses the leader and a voter when fewer than min_voters\n"
	    "would be left (set-setting --min-voters). To lower the floor, run set-setting first.\n"
	    "To drop the leader, move it first: transfer-leader --group=cluster.\n\n",
	    to);
	fputs(
	    "transfer-leader moves the leader of a group (cluster for the cluster group) to the voter\n"
	    "--node, or without --node to the voter with an ok report and the most log. The voter\n"
	    "must have an ok health report and every committed entry. The group takes no publish\n"
	    "until the transfer ends, at most one election timeout. You need admin on \"*\". The\n"
	    "tool waits for the new leader, at most -t. It exits 0 when the voter leads, 1 when the\n"
	    "leader refused, the transfer timed out or another voter won, 4 when -t passed first.\n\n",
	    to);
	fputs("resolve-txn rolls back a prepared transaction that no client decides. The log of the\n"
	      "server names the oldest one. If the database of the client has committed, its messages\n"
	      "are lost. You need admin on \"*\" or the certificate that prepared it. Without --force\n"
	      "the tool prints what it would do, rolls back nothing and exits 5. It exits 0 when the\n"
	      "transaction is rolled back (also when it was before), 1 when it is committed or\n"
	      "unknown.\n\n",
	      to);
	fputs(
	    "Options (a value follows = or a space, as in --host=HOST or --host HOST; a short letter\n"
	    "takes a space or no space, as in -H HOST or -HHOST):\n"
	    "  -h, --help             show this text\n"
	    "  -v, --version          show the version\n"
	    "  --node=HOST:PORT       the node to add, promote, drop or make leader; for\n"
	    "                         start-cluster, a node of the cluster (repeat it)\n"
	    "  --group=NAME           transfer-leader only: the group, cluster for the cluster group\n"
	    "  --voters=N             start-cluster only: voters of the cluster, 3 or 5 (default 3)\n"
	    "  --healthy-wait=SECONDS start-cluster only: how long to wait after the commit for the\n"
	    "                         leader to list every node with a health report (default 60)\n"
	    "  --max-frame-bytes=SIZE start-cluster, set-setting: largest piece of a message in one "
	    "frame\n"
	    "                         on a node link, 64KB to 8MB (default 256KB)\n"
	    "  --max-inflight-appends=N  start-cluster, set-setting: AppendEntries that one peer may\n"
	    "                         leave unanswered, 1 to 1024 (default 4)\n"
	    "  --min-voters=N         start-cluster, set-setting: fewest voters that drop-node may\n"
	    "                         leave, 2 to 5, at most --voters (default 3). set-setting\n"
	    "                         refuses a value above the voters: run add-node first\n"
	    "  --max-groups=N         start-cluster, set-setting: most data groups, the default\n"
	    "                         one included, 1 to 256 (default 16). A lower value keeps the\n"
	    "                         groups that exist\n"
	    "  --read-only            add-node only: keep the node non-voting\n"
	    "  --id=GROUP:INDEX       resolve-txn only: the transaction, as the server log prints it\n"
	    "  --abort                resolve-txn only: roll it back\n"
	    "  --force                resolve-txn only: roll back (without it, a dry run)\n"
	    "  -H, --host=HOST        node to call (default 127.0.0.1)\n"
	    "  -p, --port=PORT        client port of the node (default 7443)\n"
	    "  -c, --cert=FILE        client certificate, PEM (required)\n"
	    "  -k, --key=FILE         key of the client certificate, PEM (required)\n"
	    "  -A, --ca=FILE          CA that signed the server certificates, PEM (required)\n"
	    "  -s, --server-id=ID     SPIFFE ID the server must present (default: check the chain "
	    "only)\n"
	    "  -t, --timeout=SECONDS  limit for connect, read and write (default 10)\n"
	    "  --profile=NAME         read the options left out from a profile (default: RR_PROFILE,\n"
	    "                         else \"default\" when it exists and no --cert, --key or --ca\n"
	    "                         is given), ~/.config/ratchet/profiles/NAME/profile.conf\n\n"
	    "Exit codes of every command: 0 done, 1 refused, 2 usage error, 3 no answer from the node\n"
	    "(a change that was sent may be done: look before you run it again), 4 to 7 as above.\n",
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

/* in_group: the row is a member of one group, and not_open says whether it is that group. */
static void reasons_text(uint32_t reasons, bool in_group, bool not_open, char *out, size_t cap)
{
	size_t used = 0;

	out[0] = '\0';

	if ((reasons & RRC_HEALTH_EXT_MISSING) != 0) {
		used += (size_t) snprintf(out + used, cap - used, "extension missing");
	}

	if ((reasons & RRC_HEALTH_APPLY_STOPPED) != 0 && used < cap) {
		used += (size_t) snprintf(out + used, cap - used, "%sapply stopped", used > 0 ? ", " : "");
	}

	if (((reasons & RRC_HEALTH_GROUP_NOT_OPEN) != 0 || not_open) && used < cap) {
		snprintf(out + used, cap - used, "%s%s group not open", used > 0 ? ", " : "",
		         not_open ? "this" : (in_group ? "another" : "a"));
	}

	if (out[0] == '\0') {
		snprintf(out, cap, "-");
	}
}

typedef enum {
	CMD_LIST,
	CMD_GROUPS,
	CMD_ADD,
	CMD_PROMOTE,
	CMD_DROP,
	CMD_START,
	CMD_SHOW,
	CMD_SET,
	CMD_TRANSFER
} command_t;

#define HEALTHY_WAIT_DEFAULT_S 60u
#define HEALTHY_WAIT_MAX_S 3600u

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

static int show_settings(rrc_conn_t *c)
{
	rrc_cluster_settings_t s;
	rrc_status_t st = rrc_cluster_settings(c, &s);

	if (st != RRC_OK) {
		return cli_report("rr_cluster", c, st);
	}

	printf("max_frame_bytes = %llu\nmax_inflight_appends = %llu\nmin_voters = %llu\n"
	       "max_groups = %llu\n",
	       (unsigned long long) s.max_frame_bytes, (unsigned long long) s.max_inflight_appends,
	       (unsigned long long) s.min_voters, (unsigned long long) s.max_groups);
	return 0;
}

static int set_setting(rrc_conn_t *c, uint16_t key, const rrc_cluster_settings_t *s)
{
	const char *name;
	uint64_t value;

	switch (key) {
		case RRC_SETTING_MAX_FRAME_BYTES:
			name = "max_frame_bytes";
			value = s->max_frame_bytes;
			break;
		case RRC_SETTING_MAX_INFLIGHT_APPENDS:
			name = "max_inflight_appends";
			value = s->max_inflight_appends;
			break;
		case RRC_SETTING_MIN_VOTERS:
			name = "min_voters";
			value = s->min_voters;
			break;
		default:
			name = "max_groups";
			value = s->max_groups;
			break;
	}

	int restart = 0;
	rrc_status_t st = rrc_set_setting(c, key, value, &restart);

	if (st == RRC_ERR_SERVER && rrc_last_server_error(c) == RRC_SRV_MIN_VOTERS_ABOVE) {
		fprintf(stderr,
		        "rr_cluster: min_voters = %llu is above the voters of the cluster: to raise the "
		        "voters, run add-node first, then set min_voters\n",
		        (unsigned long long) value);
		return CLI_EXIT_FAIL;
	}

	if (st != RRC_OK) {
		return cli_report("rr_cluster", c, st);
	}

	printf("rr_cluster: the leader accepted %s = %llu\n", name, (unsigned long long) value);

	if (restart != 0) {
		printf("rr_cluster: every node uses the new value after its next restart\n");
	}

	return 0;
}

void cluster_print_nodes(rrc_node_t *nodes, size_t count, bool in_group)
{
	const char *indent = in_group ? "  " : "";

	qsort(nodes, count, sizeof(*nodes), by_id);
	printf("%s%-24s %-9s %-10s %-10s %-11s %s\n", indent, "ADDRESS", "ROLE", "VOTING", "HEALTH",
	       "ID", "REASONS");

	for (size_t i = 0; i < count; i++) {
		char addr[RRC_NODE_HOST_MAX + 16];
		char why[64];

		if (nodes[i].port != 0) {
			snprintf(addr, sizeof(addr), "%s:%u", nodes[i].host, (unsigned) nodes[i].port);
		} else {
			snprintf(addr, sizeof(addr), "%s", nodes[i].self ? "(this node)" : "-");
		}

		reasons_text(nodes[i].reasons, in_group, nodes[i].group_not_open != 0, why, sizeof(why));
		printf("%s%-24s %-9s %-10s %-10s %-11d %s\n", indent, addr,
		       nodes[i].leader ? "leader" : "follower",
		       nodes[i].voting ? "yes" : (nodes[i].read_only ? "read-only" : "no"),
		       state_name(nodes[i].state), (int) nodes[i].id, why);
	}
}

static int list_nodes(rrc_conn_t *c)
{
	rrc_node_t *nodes = NULL;
	size_t count = 0;
	int exit_code = 0;
	rrc_status_t st = rrc_node_list(c, &nodes, &count);

	if (st != RRC_OK) {
		return cli_report("rr_cluster", c, st);
	}

	cluster_print_nodes(nodes, count, false);

	/* The worst node decides: CLI_EXIT_UNHEALTHY is above CLI_EXIT_DEGRADED. */
	for (size_t i = 0; i < count; i++) {
		int code = cli_health_exit(nodes[i].state);

		exit_code = code > exit_code ? code : exit_code;
	}

	rrc_node_free(nodes);
	return exit_code;
}

/* Name each group that the node leads; the cluster group when the list names none. */
static void hint_led_groups(rrc_conn_t *c, const char *host, uint16_t port)
{
	rrc_group_t *groups = NULL;
	size_t count = 0;
	size_t named = 0;

	if (rrc_group_list(c, &groups, &count) == RRC_OK) {
		for (size_t i = 0; i < count; i++) {
			if (groups[i].leader_port == port && strcmp(groups[i].leader_host, host) == 0) {
				fprintf(stderr,
				        "rr_cluster: move the leader first: rr_cluster transfer-leader "
				        "--group=%s\n",
				        groups[i].name);
				named++;
			}
		}
	}

	rrc_group_free(groups);

	if (named == 0) {
		fprintf(stderr, "rr_cluster: move the leader first: rr_cluster transfer-leader "
		                "--group=cluster\n");
	}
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

	if (st == RRC_ERR_SERVER && rrc_last_server_error(c) == RRC_SRV_MIN_VOTERS_FLOOR) {
		rrc_cluster_settings_t s = {0};

		(void) rrc_cluster_settings(c, &s);
		fprintf(
		    stderr,
		    "rr_cluster: drop-node refused: it would leave fewer voters than min_voters = %llu; "
		    "run add-node to replace the voter first, or lower min_voters with set-setting\n",
		    (unsigned long long) s.min_voters);
		return CLI_EXIT_FAIL;
	}

	if (st != RRC_OK) {
		int code = cli_report("rr_cluster", c, st);

		if (st == RRC_ERR_SERVER && rrc_last_server_error(c) == RRC_SRV_MEMBER_IS_LEADER) {
			hint_led_groups(c, host, port);
		}

		return code;
	}

	printf("rr_cluster: the leader accepted the change for %s:%u (node id %d); run list-nodes "
	       "to see the result\n",
	       host, (unsigned) port, (int) node_id);
	return 0;
}

static const char *refusal_fix(rrc_status_t st, int server_error)
{
	if (st != RRC_ERR_SERVER) {
		return "check that the node runs and that its client port is reachable";
	}

	switch (server_error) {
		case RRC_SRV_NOT_FORMING:
			return "the node has a saved member list: wipe its data folder or leave it out";
		case RRC_SRV_SELF_NOT_IN_LIST:
			return "write the node as in its certificate: host and port";
		case RRC_SRV_DENIED:
			return "use a certificate that has admin on \"*\"";
		case RRC_SRV_BAD_REQUEST:
			return "the list needs 3 to 16 nodes, 3 or 5 voters and no address twice";
		default:
			return "read the log of the node";
	}
}

static void print_refusal(const char *request, const rrc_found_node_t *n, rrc_status_t st,
                          int server_error)
{
	fprintf(stderr, "rr_cluster: node %s:%u failed %s: %s\n  fix: %s\n", n->host,
	        (unsigned) n->port, request,
	        st == RRC_ERR_SERVER ? rrc_server_strerror(server_error) : rrc_strerror(st),
	        refusal_fix(st, server_error));
}

static void report_refusal(const char *request, const rrc_found_node_t *n, const rrc_conn_t *c,
                           rrc_status_t st)
{
	print_refusal(request, n, st, st == RRC_ERR_SERVER ? rrc_last_server_error(c) : RRC_SRV_NONE);
}

static void abort_all(rrc_conn_t *const *conns, size_t from, size_t count,
                      const rrc_found_node_t *nodes)
{
	for (size_t i = from; i < count; i++) {
		rrc_status_t st = rrc_found_abort(conns[i]);

		if (st != RRC_OK) {
			fprintf(stderr,
			        "rr_cluster: node %s:%u did not confirm the abort: %s; it drops the held list "
			        "by itself (prepare_hold_timeout)\n",
			        nodes[i].host, (unsigned) nodes[i].port, rrc_strerror(st));
		}
	}
}

/* A refusal outranks no answer: running it again cannot fix a refusal. */
static int worse(int a, int b)
{
	return a == CLI_EXIT_FAIL || b == CLI_EXIT_FAIL ? CLI_EXIT_FAIL : (a != CLI_EXIT_OK ? a : b);
}

static void close_all(rrc_conn_t **conns, size_t count)
{
	for (size_t i = 0; i < count; i++) {
		rrc_close(conns[i]);
		conns[i] = NULL;
	}
}

static int report_wait(const rrc_found_node_t *nodes, size_t count, uint32_t wait_s,
                       const rrc_found_wait_t *w)
{
	fprintf(stderr, "rr_cluster: the cluster is not healthy after %u s (--healthy-wait = %u)\n",
	        (unsigned) wait_s, (unsigned) wait_s);

	if (!w->leader_known) {
		fprintf(stderr, "  no node knows a leader\n");
	} else if (!w->leader_view) {
		fprintf(stderr, "  a leader is known but did not answer\n");
	} else if (!w->founded) {
		fprintf(stderr, "  the leader has not applied the founding member list\n");
	}

	for (size_t i = 0; i < count; i++) {
		const char *why = !w->node[i].answered   ? "did not answer"
		                  : !w->node[i].listed   ? "is not listed by the leader"
		                  : !w->node[i].reported ? "has no health report at the leader"
		                                         : NULL;

		if (why != NULL) {
			fprintf(stderr, "  node %s:%u %s\n", nodes[i].host, (unsigned) nodes[i].port, why);
		}
	}

	fprintf(stderr, "  nothing was wiped and the nodes keep running as members: run list-nodes, or "
	                "wipe every data folder and run start-cluster again\n");
	return CLI_EXIT_NOT_FINISHED;
}

/* Gives a forming node the member list of the cluster. A node that is listed already is skipped. */
static int join_step(const cli_conn_opts_t *conn, rrc_conn_t *c, const char *host, uint16_t port)
{
	rrc_options_t base = {0};
	rrc_found_joiner_t j;
	rrc_found_node_t node = {.port = port};
	rrc_status_t st;

	base.host = conn->host;
	base.port = conn->port;
	base.cert_file = conn->cert;
	base.key_file = conn->key;
	base.ca_file = conn->ca;
	base.server_id = conn->server_id;
	base.timeout_ms = conn->timeout_ms;
	snprintf(node.host, sizeof(node.host), "%s", host);
	st = rrc_found_joiner(c, &base, host, port, &j);

	if (st == RRC_ERR_ARG && j.voters < 2) {
		fprintf(stderr,
		        "rr_cluster: add-node needs a cluster of 2 or more voters (it has %u): nothing was "
		        "changed\n",
		        j.voters);
		return CLI_EXIT_FAIL;
	}

	if (st == RRC_ERR_SERVER && j.server_error == RRC_SRV_BUSY) {
		fprintf(stderr,
		        "rr_cluster: the cluster still lists %s:%u while the node is forming: its "
		        "drop-node has not applied yet. Nothing was changed: run add-node again in a "
		        "moment\n",
		        host, (unsigned) port);
		return CLI_EXIT_FAIL;
	}

	if (st != RRC_OK) {
		print_refusal("the member list", &node, st, j.server_error);
		fprintf(stderr, "  the node %s:%u was not added\n", host, (unsigned) port);
		return cli_status_exit(st);
	}

	return 0;
}

static int start_cluster(const cli_conn_opts_t *conn, const rrc_found_node_t *nodes, size_t count,
                         unsigned voters, const rrc_cluster_settings_t *settings, uint32_t wait_s)
{
	rrc_conn_t *conns[RRC_FOUND_NODES_MAX] = {NULL};
	rrc_status_t st[RRC_FOUND_NODES_MAX];
	uint32_t digest = 0;
	size_t failed = 0;
	size_t committed = 0;
	int code = CLI_EXIT_OK;
	rrc_options_t base = {0};
	rrc_found_wait_t wait = {0};

	for (size_t i = 0; i < count; i++) {
		cli_conn_opts_t o = *conn;
		int one;

		o.host = nodes[i].host;
		o.port = nodes[i].port;
		one = cli_connect("rr_cluster", &o, &conns[i]);

		if (one == CLI_EXIT_USAGE) {
			close_all(conns, count);
			return CLI_EXIT_USAGE;
		}

		code = worse(code, one);
	}

	if (code != CLI_EXIT_OK) {
		close_all(conns, count);
		fprintf(stderr, "rr_cluster: no node was changed: fix the connections and run it again\n");
		return code;
	}

	for (size_t i = 0; i < count; i++) {
		st[i] = rrc_found_prepare(conns[i], voters, settings, nodes, count, &digest);

		if (st[i] != RRC_OK) {
			report_refusal("FOUND_PREPARE", &nodes[i], conns[i], st[i]);
			code = worse(code, cli_status_exit(st[i]));
		}
	}

	if (code != CLI_EXIT_OK) {
		abort_all(conns, 0, count, nodes);
		close_all(conns, count);
		fprintf(stderr, "rr_cluster: the founding was aborted: every node is forming, nothing is "
		                "saved\n");
		return code;
	}

	for (size_t i = 0; i < count; i++) {
		st[i] = rrc_found_commit(conns[i], digest);

		if (st[i] == RRC_OK) {
			committed++;
			continue;
		}

		report_refusal("FOUND_COMMIT", &nodes[i], conns[i], st[i]);
		failed++;

		if (committed == 0) {
			abort_all(conns, i, count, nodes);
			close_all(conns, count);
			fprintf(stderr, "rr_cluster: the founding was aborted: no node committed, nothing is "
			                "saved\n");
			return cli_status_exit(st[i]);
		}
	}

	close_all(conns, count);

	if (failed > 0) {
		fprintf(stderr,
		        "rr_cluster: %u of %u nodes committed and keep their member list; nothing "
		        "was wiped: stop the nodes, wipe their data folders and run it again\n",
		        (unsigned) committed, (unsigned) count);
		return CLI_EXIT_FAIL;
	}

	base.cert_file = conn->cert;
	base.key_file = conn->key;
	base.ca_file = conn->ca;
	base.server_id = conn->server_id;
	base.timeout_ms = conn->timeout_ms;
	st[0] = rrc_found_wait(&base, nodes, count, wait_s * 1000u, &wait);

	if (st[0] == RRC_ERR_TIMEOUT) {
		return report_wait(nodes, count, wait_s, &wait);
	}

	if (st[0] != RRC_OK) {
		fprintf(stderr, "rr_cluster: cannot wait for the cluster: %s\n", rrc_strerror(st[0]));
		return CLI_EXIT_NOT_FINISHED;
	}

	printf("rr_cluster: the cluster of %u nodes (%u voters) is healthy\n", (unsigned) count,
	       voters);
	printf("  max_frame_bytes = %llu\n  max_inflight_appends = %llu\n  min_voters = %llu\n"
	       "  max_groups = %llu\n",
	       (unsigned long long) settings->max_frame_bytes,
	       (unsigned long long) settings->max_inflight_appends,
	       (unsigned long long) settings->min_voters, (unsigned long long) settings->max_groups);
	return 0;
}

static int parse_command(const char *name, command_t *cmd)
{
	if (strcmp(name, "start-cluster") == 0) {
		*cmd = CMD_START;
	} else if (strcmp(name, "list-nodes") == 0) {
		*cmd = CMD_LIST;
	} else if (strcmp(name, "list-groups") == 0) {
		*cmd = CMD_GROUPS;
	} else if (strcmp(name, "show-settings") == 0) {
		*cmd = CMD_SHOW;
	} else if (strcmp(name, "set-setting") == 0) {
		*cmd = CMD_SET;
	} else if (strcmp(name, "add-node") == 0) {
		*cmd = CMD_ADD;
	} else if (strcmp(name, "promote-node") == 0) {
		*cmd = CMD_PROMOTE;
	} else if (strcmp(name, "drop-node") == 0) {
		*cmd = CMD_DROP;
	} else if (strcmp(name, "transfer-leader") == 0) {
		*cmd = CMD_TRANSFER;
	} else {
		return -1;
	}

	return 0;
}

static int run_start(const cli_conn_opts_t *conn, const char *const *texts, size_t text_count,
                     unsigned voters, const rrc_cluster_settings_t *settings, uint32_t wait_s)
{
	rrc_found_node_t nodes[RRC_FOUND_NODES_MAX];

	if (text_count < RRC_FOUND_NODES_MIN) {
		fprintf(stderr, "rr_cluster: start-cluster needs at least %u --node options (got %u)\n",
		        (unsigned) RRC_FOUND_NODES_MIN, (unsigned) text_count);
		return CLI_EXIT_USAGE;
	}

	if (voters > text_count) {
		fprintf(stderr, "rr_cluster: --voters = %u is more than the %u nodes\n", voters,
		        (unsigned) text_count);
		return CLI_EXIT_USAGE;
	}

	if (settings->min_voters > voters) {
		fprintf(stderr, "rr_cluster: --min-voters = %u is more than --voters = %u\n",
		        (unsigned) settings->min_voters, voters);
		return CLI_EXIT_USAGE;
	}

	for (size_t i = 0; i < text_count; i++) {
		if (node_arg(texts[i], nodes[i].host, &nodes[i].port) != 0) {
			return CLI_EXIT_USAGE;
		}

		for (size_t j = 0; j < i; j++) {
			if (nodes[j].port == nodes[i].port && strcmp(nodes[j].host, nodes[i].host) == 0) {
				fprintf(stderr, "rr_cluster: --node is given twice: %s\n", texts[i]);
				return CLI_EXIT_USAGE;
			}
		}
	}

	return start_cluster(conn, nodes, text_count, voters, settings, wait_s);
}

int main(int argc, char **argv)
{
	enum {
		OPT_READ_ONLY = CLI_OPT_FIRST_FREE,
		OPT_NODE,
		OPT_VOTERS,
		OPT_HEALTHY_WAIT,
		OPT_MAX_FRAME_BYTES,
		OPT_MAX_INFLIGHT,
		OPT_MIN_VOTERS,
		OPT_MAX_GROUPS,
		OPT_GROUP
	};
	static const struct option longopts[] = {
	    {"help", no_argument, NULL, 'h'},
	    {"read-only", no_argument, NULL, OPT_READ_ONLY},
	    {"node", required_argument, NULL, OPT_NODE},
	    {"voters", required_argument, NULL, OPT_VOTERS},
	    {"healthy-wait", required_argument, NULL, OPT_HEALTHY_WAIT},
	    {"max-frame-bytes", required_argument, NULL, OPT_MAX_FRAME_BYTES},
	    {"max-inflight-appends", required_argument, NULL, OPT_MAX_INFLIGHT},
	    {"min-voters", required_argument, NULL, OPT_MIN_VOTERS},
	    {"max-groups", required_argument, NULL, OPT_MAX_GROUPS},
	    {"group", required_argument, NULL, OPT_GROUP},
	    CLI_COMMON_LONG_OPTIONS,
	    {NULL, 0, NULL, 0}};
	cli_conn_opts_t conn;
	rrc_conn_t *c = NULL;
	command_t cmd;
	char node_host[RRC_NODE_HOST_MAX + 1] = {0};
	uint16_t node_port = 0;
	const char *node_texts[RRC_FOUND_NODES_MAX];
	size_t node_count = 0;
	unsigned voters = 3;
	uint64_t wait_s = HEALTHY_WAIT_DEFAULT_S;
	uint64_t v;
	rrc_cluster_settings_t settings;
	int read_only = 0;
	const char *group = NULL;
	unsigned given = 0;
	uint16_t set_key = 0;
	int code;
	int exit_code;

	rrc_cluster_settings_default(&settings);

	if (argc == 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
		cluster_usage(stdout);
		return CLI_EXIT_OK;
	}

	if (argc == 2 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-v") == 0)) {
		cli_print_version("rr_cluster");
		return CLI_EXIT_OK;
	}

	if (argc >= 2 && strcmp(argv[1], "resolve-txn") == 0) {
		return cluster_resolve_txn(argc - 1, argv + 1);
	}

	if (argc < 2 || parse_command(argv[1], &cmd) != 0) {
		cluster_usage(stderr);
		return CLI_EXIT_USAGE;
	}

	argc--;
	argv++;
	cli_conn_opts_init(&conn);

	while ((code = cli_getopt(argc, argv, "", longopts)) != -1) {
		int taken;

		if (cmd == CMD_START && (code == CLI_OPT_HOST || code == CLI_OPT_PORT)) {
			fprintf(stderr,
			        "rr_cluster: start-cluster takes its nodes from --node: --%s does not "
			        "apply\n",
			        cli_option_name(longopts, code));
			return CLI_EXIT_USAGE;
		}

		taken = cli_conn_opts_take(&conn, code, optarg);

		if (taken < 0) {
			fprintf(stderr, "rr_cluster: bad value for --%s: %s\n", cli_option_name(longopts, code),
			        optarg);
			return CLI_EXIT_USAGE;
		}

		if (taken > 0) {
			continue;
		}

		if (code == 'h') {
			cluster_usage(stdout);
			return CLI_EXIT_OK;
		}

		if (code == CLI_OPT_VERSION) {
			cli_print_version("rr_cluster");
			return CLI_EXIT_OK;
		}

		if (code == OPT_READ_ONLY && cmd == CMD_ADD) {
			read_only = 1;
		} else if (code == OPT_GROUP && cmd == CMD_TRANSFER && group == NULL) {
			if (optarg[0] == '\0' || strlen(optarg) > RRC_TOPIC_NAME_MAX) {
				fprintf(stderr, "rr_cluster: --group must be 1 to %u bytes: %s\n",
				        (unsigned) RRC_TOPIC_NAME_MAX, optarg);
				return CLI_EXIT_USAGE;
			}

			group = optarg;
		} else if (code == OPT_NODE && cmd == CMD_START) {
			if (node_count == RRC_FOUND_NODES_MAX) {
				fprintf(stderr, "rr_cluster: start-cluster takes at most %u --node options\n",
				        (unsigned) RRC_FOUND_NODES_MAX);
				return CLI_EXIT_USAGE;
			}

			node_texts[node_count++] = optarg;
		} else if (code == OPT_NODE && cmd != CMD_LIST && cmd != CMD_GROUPS && cmd != CMD_SHOW &&
		           cmd != CMD_SET && node_count == 0) {
			node_texts[node_count++] = optarg;
		} else if (code == OPT_VOTERS && cmd == CMD_START) {
			if (cli_parse_u64(optarg, &v) != 0 || (v != 3 && v != 5)) {
				fprintf(stderr, "rr_cluster: --voters must be 3 or 5: %s\n", optarg);
				return CLI_EXIT_USAGE;
			}

			voters = (unsigned) v;
		} else if (code == OPT_HEALTHY_WAIT && cmd == CMD_START) {
			if (cli_parse_u64(optarg, &wait_s) != 0 || wait_s < 1 || wait_s > HEALTHY_WAIT_MAX_S) {
				fprintf(stderr, "rr_cluster: --healthy-wait must be 1 to %u seconds: %s\n",
				        HEALTHY_WAIT_MAX_S, optarg);
				return CLI_EXIT_USAGE;
			}
		} else if ((cmd == CMD_START || cmd == CMD_SET) && code == OPT_MAX_FRAME_BYTES) {
			given++;
			set_key = RRC_SETTING_MAX_FRAME_BYTES;
			if (cli_parse_size(optarg, &settings.max_frame_bytes) != 0 ||
			    settings.max_frame_bytes < RRC_MAX_FRAME_BYTES_MIN ||
			    settings.max_frame_bytes > RRC_MAX_FRAME_BYTES_MAX) {
				fprintf(stderr, "rr_cluster: --max-frame-bytes must be 64KB to 8MB: %s\n", optarg);
				return CLI_EXIT_USAGE;
			}
		} else if ((cmd == CMD_START || cmd == CMD_SET) && code == OPT_MAX_INFLIGHT) {
			given++;
			set_key = RRC_SETTING_MAX_INFLIGHT_APPENDS;
			if (cli_parse_u64(optarg, &settings.max_inflight_appends) != 0 ||
			    settings.max_inflight_appends < RRC_MAX_INFLIGHT_APPENDS_MIN ||
			    settings.max_inflight_appends > RRC_MAX_INFLIGHT_APPENDS_MAX) {
				fprintf(stderr, "rr_cluster: --max-inflight-appends must be %u to %u: %s\n",
				        RRC_MAX_INFLIGHT_APPENDS_MIN, RRC_MAX_INFLIGHT_APPENDS_MAX, optarg);
				return CLI_EXIT_USAGE;
			}
		} else if ((cmd == CMD_START || cmd == CMD_SET) && code == OPT_MIN_VOTERS) {
			given++;
			set_key = RRC_SETTING_MIN_VOTERS;
			if (cli_parse_u64(optarg, &settings.min_voters) != 0 ||
			    settings.min_voters < RRC_MIN_VOTERS_MIN ||
			    settings.min_voters > RRC_MIN_VOTERS_MAX) {
				fprintf(stderr, "rr_cluster: --min-voters must be %u to %u: %s\n",
				        RRC_MIN_VOTERS_MIN, RRC_MIN_VOTERS_MAX, optarg);
				return CLI_EXIT_USAGE;
			}
		} else if ((cmd == CMD_START || cmd == CMD_SET) && code == OPT_MAX_GROUPS) {
			given++;
			set_key = RRC_SETTING_MAX_GROUPS;
			if (cli_parse_u64(optarg, &settings.max_groups) != 0 ||
			    settings.max_groups < RRC_MAX_GROUPS_MIN ||
			    settings.max_groups > RRC_MAX_GROUPS_MAX) {
				fprintf(stderr, "rr_cluster: --max-groups must be %u to %u: %s\n",
				        RRC_MAX_GROUPS_MIN, RRC_MAX_GROUPS_MAX, optarg);
				return CLI_EXIT_USAGE;
			}
		} else {
			cluster_usage(stderr);
			return CLI_EXIT_USAGE;
		}
	}

	code = cli_conn_opts_resolve("rr_cluster", &conn);

	if (code != CLI_EXIT_OK) {
		return code;
	}

	if (argc - optind != 0) {
		cluster_usage(stderr);
		return CLI_EXIT_USAGE;
	}

	if (cmd == CMD_START) {
		return run_start(&conn, node_texts, node_count, voters, &settings, (uint32_t) wait_s);
	}

	if (cmd == CMD_SET && given != 1) {
		fprintf(stderr, "rr_cluster: set-setting needs exactly one of --max-frame-bytes, "
		                "--max-inflight-appends, --min-voters and --max-groups\n");
		return CLI_EXIT_USAGE;
	}

	if (cmd == CMD_TRANSFER && group == NULL) {
		fprintf(stderr, "rr_cluster: --group=NAME is required\n");
		return CLI_EXIT_USAGE;
	}

	if (cmd == CMD_TRANSFER && node_count > 0 &&
	    node_arg(node_texts[0], node_host, &node_port) != 0) {
		return CLI_EXIT_USAGE;
	}

	if (cmd != CMD_LIST && cmd != CMD_GROUPS && cmd != CMD_SHOW && cmd != CMD_SET &&
	    cmd != CMD_TRANSFER) {
		if (node_count == 0) {
			fprintf(stderr, "rr_cluster: --node=HOST:PORT is required\n");
			return CLI_EXIT_USAGE;
		}

		if (node_arg(node_texts[0], node_host, &node_port) != 0) {
			return CLI_EXIT_USAGE;
		}
	}

	code = cli_connect("rr_cluster", &conn, &c);

	if (code != CLI_EXIT_OK) {
		return code;
	}

	exit_code = cmd == CMD_ADD ? join_step(&conn, c, node_host, node_port) : 0;

	if (exit_code == 0 && cmd == CMD_SHOW) {
		exit_code = show_settings(c);
	} else if (exit_code == 0 && cmd == CMD_GROUPS) {
		exit_code = cluster_list_groups(c);
	} else if (exit_code == 0 && cmd == CMD_TRANSFER) {
		exit_code = cluster_transfer_leader(c, group, node_count > 0 ? node_host : NULL, node_port,
		                                    cli_timeout_ms(&conn));
	} else if (exit_code == 0 && cmd == CMD_SET) {
		exit_code = set_setting(c, set_key, &settings);
	} else if (exit_code == 0) {
		exit_code =
		    cmd == CMD_LIST ? list_nodes(c) : change_node(c, cmd, node_host, node_port, read_only);
	}

	rrc_close(c);
	return exit_code;
}
