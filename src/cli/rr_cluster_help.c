/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "cli_common.h"
#include "rr_cluster.h"

typedef struct {
	const char *name;
	const char *args;
	const char *summary;
	const char *text;
	const char *options;
} help_t;

static const char node_text[] =
    "A node is named by its address HOST:PORT, as written in its certificate and in the peer\n"
    "lines. Write an IPv6 address in brackets: [::1]:7443. The node id is a hash of the\n"
    "address: the leader derives it and the command prints it.\n\n";

static const char membership_text[] =
    "You need admin on \"*\". The leader accepts the change and answers at once: run\n"
    "list-nodes to see the result. The exit code is 0 when the leader accepted the change, 1\n"
    "when it refused, 8 when it did not take the change within -t (nothing changed).\n\n";

static const char settings_options[] =
    "  --max-frame-bytes=SIZE largest piece of a message in one frame on a node link, 64KB\n"
    "                         to 8MB (default 256KB)\n"
    "  --max-inflight-appends=N  AppendEntries that one peer may leave unanswered, 1 to 1024\n"
    "                         (default 4)\n"
    "  --min-voters=N         fewest voters that drop-node may leave, 2 to 5 (default 3)\n"
    "  --max-groups=N         most data groups, the default one included, 1 to 256\n"
    "                         (default 16)\n";

static const help_t helps[] = {
    {"start-cluster",
	 "--node=HOST:PORT --node=HOST:PORT --node=HOST:PORT ...\n"
	 "                                [--voters=3|5] [--healthy-wait=SECONDS]\n"
	 "                                [--max-frame-bytes=SIZE] [--max-inflight-appends=N]\n"
	 "                                [--min-voters=N] [--max-groups=N] [options]",
	 "found a cluster from forming nodes",
	 "Found a cluster. Name every node with --node (3 to 16 nodes). Each node must be forming:\n"
	 "it has no saved member list. You need admin on \"*\" on every node. The first --voters\n"
	 "nodes become voters (3 or 5, default 3) and the others learners. The tool connects to\n"
	 "every node itself, so --host and --port do not apply.\n\n"
	 "The tool asks every node to hold the list. When every node agrees it tells every node to\n"
	 "save the list and start as a member. Any refusal before that leaves every node forming,\n"
	 "with nothing saved. A node saves the list before it answers: when the first node gives\n"
	 "no answer or an internal error, it may have saved the list, and the tool names it. After\n"
	 "that the tool waits for the leader to list every node with a health report, up to\n"
	 "--healthy-wait seconds. A founding that fails after the commit wipes nothing: stop the\n"
	 "nodes, wipe their data folders and run start-cluster again.\n\n"
	 "The settings that every node must share are set here and saved by every node: they are\n"
	 "not in rr.conf. The tool prints the values that the cluster got. --min-voters is at\n"
	 "most --voters.\n\n"
	 "The exit code is 0 when the cluster is healthy, 1 when a node refused, 3 when a node\n"
	 "gave no answer before a node committed, 4 when the nodes committed but the wait ended\n"
	 "first.\n\n",
	 "  --node=HOST:PORT       a node of the cluster; repeat it for each node\n"
	 "  --voters=N             voters of the cluster, 3 or 5 (default 3)\n"
	 "  --healthy-wait=SECONDS how long to wait after the commit for the leader to list every\n"
	 "                         node with a health report, 1 to 3600 (default 60)\n"},
    {"list-nodes", "[options]", "list the members of the cluster and their health",
	 "List the members of the cluster and the health of each, as the node that you connect to\n"
	 "knows it. Any node answers. You need monitor or admin on \"*\".\n\n"
	 "A node with no recent report shows as unknown. A node with the reason \"a group not\n"
	 "open\" serves its other groups: list-groups shows the group. The leader role is the\n"
	 "leader of the cluster group.\n\n"
	 "The exit code is 0 when every node is ok, 6 when one is degraded or unknown, 7 when one\n"
	 "is unhealthy.\n\n",
	 NULL},
    {"list-groups", "[options]", "list the groups, their leaders and members",
	 "List the groups: the cluster group, the default group, then the others in the order they\n"
	 "were made. Each group shows its leader, its topics, the size of its log on the node that\n"
	 "you connect to (an upper bound), and its members. Any node answers. You need monitor or\n"
	 "admin on \"*\".\n\n"
	 "A group is degraded when a voter is unhealthy, has no recent report or reported the\n"
	 "group as not open on it, or no leader is known. A node that does not have the group open\n"
	 "shows no members for it: ask a node that does.\n\n"
	 "The exit code is 0 when no group is degraded, 6 when one is.\n\n",
	 NULL},
    {"show-settings", "[options]", "show the cluster-wide settings",
	 "Print the cluster-wide settings in use on the node that you connect to. You need monitor\n"
	 "or admin on \"*\".\n\n",
	 NULL},
    {"set-setting",
	 "(--max-frame-bytes=SIZE | --max-inflight-appends=N |\n"
	 "                              --min-voters=N | --max-groups=N) [options]",
	 "change one cluster-wide setting",
	 "Change one cluster-wide setting: give exactly one of the four options. The leader saves\n"
	 "the change in its log and every node applies it. You need admin on \"*\".\n\n"
	 "--max-inflight-appends, --min-voters and --max-groups act at once. --max-frame-bytes is\n"
	 "saved at once but each node uses it after its next restart: the tool says so.\n"
	 "--min-voters above the voters is refused: run add-node first. A lower --max-groups keeps\n"
	 "the groups that exist.\n\n"
	 "The exit code is 0 when the leader accepted the change (run show-settings to see it), 1\n"
	 "when it refused, 8 when it did not take the change within -t (nothing changed).\n\n",
	 NULL},
    {"add-node", "[--read-only] --node=HOST:PORT [options]", "add a node to the cluster",
	 "Add the node that listens at HOST:PORT. The leader makes it a voter by itself once it has\n"
	 "caught up. With --read-only it stays non-voting until promote-node.\n\n"
	 "The new node must be forming (no saved member list). The tool first gives it the member\n"
	 "list of the cluster (2 or more voters), and the node saves it and starts as a member. If\n"
	 "the node was then not added, it keeps that list: run add-node again. That works while\n"
	 "the members, the voters and the settings of the cluster are as the node saved them;\n"
	 "once they changed, wipe its data folder to use it again. A node that was a member of a\n"
	 "cluster before, this one or another, must always be wiped first.\n\n"
	 "An even number of voters is less fault tolerant than the odd number below it (4 voters\n"
	 "need 3 up, as 3 voters need 2).\n\n",
	 "  --node=HOST:PORT       the node to add (required)\n"
	 "  --read-only            keep the node non-voting\n"},
    {"promote-node", "--node=HOST:PORT [options]", "make a caught-up member a voter",
	 "Make a caught-up member a voter and clear --read-only. It refuses a node that is behind:\n"
	 "ask again later.\n\n",
	 "  --node=HOST:PORT       the node to promote (required)\n"},
    {"drop-node", "--node=HOST:PORT [options]", "remove a member from the cluster",
	 "Remove a member. It refuses the leader, and a voter when fewer than min_voters would be\n"
	 "left (set-setting --min-voters): to lower the floor, run set-setting first. To drop the\n"
	 "leader, move it first: transfer-leader --group=cluster.\n\n",
	 "  --node=HOST:PORT       the node to drop (required)\n"},
    {"transfer-leader", "--group=NAME [--node=HOST:PORT] [options]",
	 "move the leader of a group to another voter",
	 "Move the leader of a group (cluster for the cluster group) to the voter --node, or\n"
	 "without --node to the voter with an ok report and the most log. The voter must have an\n"
	 "ok health report and every committed entry. The group takes no publish until the\n"
	 "transfer ends, at most one election timeout. You need admin on \"*\". The tool waits for\n"
	 "the new leader, at most -t.\n\n"
	 "The exit code is 0 when the voter leads, 1 when the leader refused, the transfer timed\n"
	 "out or another voter won, 4 when -t passed first, 8 when the leader did not take the\n"
	 "transfer within -t (another one ran: nothing changed).\n\n",
	 "  --group=NAME           the group, cluster for the cluster group (required)\n"
	 "  --node=HOST:PORT       the voter to make leader (default: the leader picks)\n"},
    {"resolve-txn", "--id=GROUP:INDEX --abort [--force] [options]",
	 "roll back a prepared transaction that no client decides",
	 "Roll back a prepared transaction that no client decides. The log of the server names the\n"
	 "oldest one. If the database of the client has committed, its messages are lost. You need\n"
	 "admin on \"*\" or the certificate that prepared it.\n\n"
	 "Without --force the tool prints what it would do, rolls back nothing and exits 5. It\n"
	 "exits 0 when the transaction is rolled back (also when it was before), 1 when it is\n"
	 "committed or unknown.\n\n",
	 "  --id=GROUP:INDEX       the transaction, as the server log prints it (required)\n"
	 "  --abort                roll it back (required)\n"
	 "  --force                roll back; without it, a dry run\n"},
};

static void command_usage(FILE *to, const help_t *h)
{
	bool membership = strcmp(h->name, "add-node") == 0 || strcmp(h->name, "promote-node") == 0 ||
	                  strcmp(h->name, "drop-node") == 0;
	bool settings = strcmp(h->name, "start-cluster") == 0 || strcmp(h->name, "set-setting") == 0;

	fprintf(to, "Usage: rr_cluster %s %s\n\n%s", h->name, h->args, h->text);

	if (membership) {
		fputs(membership_text, to);
	}

	if (h->options != NULL && strstr(h->options, "--node=") != NULL) {
		fputs(node_text, to);
	}

	fputs("Options:\n"
	      "  -h, --help             show this text\n"
	      "  -v, --version          show the version\n",
	      to);

	if (h->options != NULL) {
		fputs(h->options, to);
	}

	if (settings) {
		fputs(settings_options, to);
	}

	fputs("\n", to);
	cli_conn_opts_usage(to);
}

void cluster_usage(FILE *to, const char *cmd)
{
	for (size_t i = 0; cmd != NULL && i < sizeof(helps) / sizeof(helps[0]); i++) {
		if (strcmp(helps[i].name, cmd) == 0) {
			command_usage(to, &helps[i]);
			return;
		}
	}

	fputs("Usage: rr_cluster COMMAND [options]\n\nCommands:\n", to);

	for (size_t i = 0; i < sizeof(helps) / sizeof(helps[0]); i++) {
		fprintf(to, "  %-16s %s\n", helps[i].name, helps[i].summary);
	}

	fputs("\nRun 'rr_cluster COMMAND --help' for the options of a command, and 'rr_cluster\n"
	      "--version' for the version.\n",
	      to);
}
