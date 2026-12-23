/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "cli_common.h"
#include "rr_cluster.h"

/* (id, row) order, so rows with one id keep their order. */
static bool before(const rrc_node_t *a, size_t ai, const rrc_node_t *b, size_t bi)
{
	return a->id < b->id || (a->id == b->id && ai < bi);
}

/* The row after prev in (id, row) order; prev == count starts. Quadratic: at most 16 rows. */
static size_t next_by_id(cluster_node_fn at, const void *from, size_t count, size_t prev)
{
	size_t pick = count;

	for (size_t i = 0; i < count; i++) {
		const rrc_node_t *r = at(from, i);

		if ((prev == count || before(at(from, prev), prev, r, i)) &&
		    (pick == count || before(r, i, at(from, pick), pick))) {
			pick = i;
		}
	}

	return pick;
}

static const rrc_node_t *list_row(const void *from, size_t i)
{
	return rrc_node_list_at(from, i);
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
		used +=
		    (size_t) snprintf(out + used, cap - used, "%s%s group not open", used > 0 ? ", " : "",
			                  not_open ? "this" : (in_group ? "another" : "a"));
	}

	if ((reasons & RRC_HEALTH_LOG_FULL) != 0 && used < cap) {
		used += (size_t) snprintf(out + used, cap - used, "%slog disk full", used > 0 ? ", " : "");
	}

	if ((reasons & RRC_HEALTH_INDEX_STALLED) != 0 && used < cap) {
		used += (size_t) snprintf(out + used, cap - used, "%sindex writes stalled",
		                          used > 0 ? ", " : "");
	}

	if ((reasons & RRC_HEALTH_SEGMENT_STALLED) != 0 && used < cap) {
		snprintf(out + used, cap - used, "%ssegment writes stalled", used > 0 ? ", " : "");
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

/* A node of a founding as given with --node. */
typedef struct found_node {
	uint16_t port;
	char host[RRC_NODE_HOST_MAX + 1];
} found_node_t;

/* The cluster settings as given, for a founding or set-setting. */
typedef struct found_values {
	uint64_t max_frame_bytes;
	uint64_t max_inflight_appends;
	uint64_t min_voters;
	uint64_t max_groups;
} found_values_t;

static void found_values_default(found_values_t *v)
{
	const rrc_cluster_settings_t *d = rrc_cluster_settings_defaults();

	v->max_frame_bytes = d->max_frame_bytes;
	v->max_inflight_appends = d->max_inflight_appends;
	v->min_voters = d->min_voters;
	v->max_groups = d->max_groups;
}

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

static int show_settings(rrc_conn_t **c)
{
	const rrc_cluster_settings_t *s = NULL;
	rrc_status_t st = RRC_OK;

	CLI_RETRY(st, *c, rrc_cluster_settings(*c, &s));

	if (st != RRC_OK) {
		return cli_report("rr_cluster", *c, st);
	}

	printf("max_frame_bytes = %llu\nmax_inflight_appends = %llu\nmin_voters = %llu\n"
	       "max_groups = %llu\n",
	       (unsigned long long) s->max_frame_bytes, (unsigned long long) s->max_inflight_appends,
	       (unsigned long long) s->min_voters, (unsigned long long) s->max_groups);
	return 0;
}

static int set_setting(rrc_conn_t **c, uint16_t key, const found_values_t *s)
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
	rrc_status_t st = RRC_OK;

	CLI_RETRY(st, *c, rrc_set_setting(*c, key, value, &restart));

	if (st == RRC_ERR_SERVER && rrc_last_server_error(*c) == RRC_SRV_MIN_VOTERS_ABOVE) {
		fprintf(stderr,
		        "rr_cluster: min_voters = %llu is above the voters of the cluster: to raise the "
		        "voters, run add-node first, then set min_voters\n",
		        (unsigned long long) value);
		return CLI_EXIT_FAIL;
	}

	if (st != RRC_OK) {
		return cli_report("rr_cluster", *c, st);
	}

	printf("rr_cluster: the leader accepted %s = %llu\n", name, (unsigned long long) value);

	if (restart != 0) {
		printf("rr_cluster: every node uses the new value after its next restart\n");
	}

	return 0;
}

void cluster_print_nodes(cluster_node_fn at, const void *from, size_t count, bool in_group)
{
	const char *indent = in_group ? "  " : "";
	size_t i = count;

	printf("%s%-24s %-9s %-10s %-10s %-11s %s\n", indent, "ADDRESS", "ROLE", "VOTING", "HEALTH",
	       "ID", "REASONS");

	for (size_t n = 0; n < count; n++) {
		const rrc_node_t *r = NULL;
		char addr[RRC_NODE_HOST_MAX + 16];
		char why[64];

		i = next_by_id(at, from, count, i);
		r = at(from, i);

		if (r->port != 0) {
			snprintf(addr, sizeof(addr), "%s:%u", r->host, (unsigned) r->port);
		} else {
			snprintf(addr, sizeof(addr), "%s", r->self ? "(this node)" : "-");
		}

		reasons_text(r->reasons, in_group, r->group_not_open != 0, why, sizeof(why));
		printf("%s%-24s %-9s %-10s %-10s %-11d %s\n", indent, addr,
		       r->leader ? "leader" : "follower",
		       r->voting ? "yes" : (r->read_only ? "read-only" : "no"), state_name(r->state),
		       (int) r->id, why);
	}
}

static int list_nodes(rrc_conn_t **c)
{
	rrc_node_list_t *nodes = NULL;
	int exit_code = 0;
	rrc_status_t st = RRC_OK;

	CLI_RETRY(st, *c, rrc_node_list(*c, &nodes));

	if (st != RRC_OK) {
		return cli_report("rr_cluster", *c, st);
	}

	size_t count = rrc_node_list_count(nodes);

	cluster_print_nodes(list_row, nodes, count, false);

	/* The worst node decides: CLI_EXIT_UNHEALTHY is above CLI_EXIT_DEGRADED. */
	for (size_t i = 0; i < count; i++) {
		int code = cli_health_exit(rrc_node_list_at(nodes, i)->state);

		exit_code = code > exit_code ? code : exit_code;
	}

	rrc_node_list_free(nodes);
	return exit_code;
}

/* Name each group that the node leads; the cluster group when the list names none. */
static void hint_led_groups(rrc_conn_t *c, const char *host, uint16_t port)
{
	rrc_group_list_t *groups = NULL;
	size_t named = 0;

	if (rrc_group_list(c, &groups) == RRC_OK) {
		for (size_t i = 0; i < rrc_group_list_count(groups); i++) {
			const rrc_group_t *g = rrc_group_list_at(groups, i);

			if (g->leader_port == port && strcmp(g->leader_host, host) == 0) {
				fprintf(stderr,
				        "rr_cluster: move the leader first: rr_cluster transfer-leader "
				        "--group=%s\n",
				        g->name);
				named++;
			}
		}
	}

	rrc_group_list_free(groups);

	if (named == 0) {
		fprintf(stderr, "rr_cluster: move the leader first: rr_cluster transfer-leader "
		                "--group=cluster\n");
	}
}

static int change_node(rrc_conn_t **cp, command_t cmd, const char *host, uint16_t port,
                       int read_only)
{
	int32_t node_id = 0;
	rrc_status_t st = RRC_OK;

	if (cmd == CMD_ADD) {
		CLI_RETRY(st, *cp, rrc_node_add(*cp, host, port, read_only, &node_id));
	} else if (cmd == CMD_PROMOTE) {
		CLI_RETRY(st, *cp, rrc_node_promote(*cp, host, port, &node_id));
	} else {
		CLI_RETRY(st, *cp, rrc_node_drop(*cp, host, port, &node_id));
	}

	rrc_conn_t *c = *cp;

	if (st == RRC_ERR_SERVER && rrc_last_server_error(c) == RRC_SRV_MIN_VOTERS_FLOOR) {
		const rrc_cluster_settings_t *s = NULL;
		uint64_t floor = rrc_cluster_settings(c, &s) == RRC_OK ? s->min_voters : 0;

		fprintf(
		    stderr,
		    "rr_cluster: drop-node refused: it would leave fewer voters than min_voters = %llu; "
		    "run add-node to replace the voter first, or lower min_voters with set-setting\n",
		    (unsigned long long) floor);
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
		case RRC_SRV_NO_LEADER:
			return CLI_NO_LEADER_FIX;
		default:
			return "read the log of the node";
	}
}

static void print_refusal(const char *request, const found_node_t *n, rrc_status_t st,
                          int server_error)
{
	fprintf(stderr, "rr_cluster: node %s:%u failed %s: %s\n  fix: %s\n", n->host,
	        (unsigned) n->port, request,
	        st == RRC_ERR_SERVER ? rrc_server_strerror(server_error) : rrc_strerror(st),
	        refusal_fix(st, server_error));
}

static void report_refusal(const char *request, const found_node_t *n, const rrc_conn_t *c,
                           rrc_status_t st)
{
	print_refusal(request, n, st, st == RRC_ERR_SERVER ? rrc_last_server_error(c) : RRC_SRV_NONE);
}

static void abort_all(rrc_conn_t *const *conns, size_t from, size_t count,
                      const found_node_t *nodes)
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

static int report_wait(const found_node_t *nodes, size_t count, uint32_t wait_s,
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
		uint32_t bit = 1u << i;
		const char *why = (w->answered & bit) == 0   ? "did not answer"
		                  : (w->listed & bit) == 0   ? "is not listed by the leader"
		                  : (w->reported & bit) == 0 ? "has no health report at the leader"
		                                             : NULL;

		if (why != NULL) {
			fprintf(stderr, "  node %s:%u %s\n", nodes[i].host, (unsigned) nodes[i].port, why);
		}
	}

	fprintf(stderr, "  nothing was wiped and the nodes keep running as members: run list-nodes, or "
	                "wipe every data folder and run start-cluster again\n");
	return CLI_EXIT_NOT_FINISHED;
}

/*
 * Gives a forming node the member list of the cluster. A node that is listed already is skipped.
 * Tried again within -t while the cluster still lists the node (its drop-node has not applied yet)
 * or the cluster did not take a read: nothing was changed in either case.
 */
static int join_step(const cli_conn_opts_t *conn, rrc_conn_t **c, const char *host, uint16_t port)
{
	rrc_options_t *base = NULL;
	const rrc_found_joiner_t *j = NULL;
	int joiner_error = RRC_SRV_NONE;
	unsigned voters = 0;
	found_node_t node = {.port = port};
	rrc_status_t st = rrc_options_new(&base);
	cli_retry_t r;
	int code = RRC_SRV_NONE;

	if (st == RRC_OK) {
		st = rrc_options_set_node(base, conn->host, conn->port);
	}

	if (st == RRC_OK) {
		st = rrc_options_set_tls(base, conn->cert, conn->key, conn->ca);
	}

	if (st == RRC_OK) {
		st = rrc_options_set_server_id(base, conn->server_id);
	}

	if (st != RRC_OK) {
		rrc_options_free(base);
		fprintf(stderr, "rr_cluster: cannot set the connection options: %s\n", rrc_strerror(st));
		return cli_status_exit(st);
	}

	snprintf(node.host, sizeof(node.host), "%s", host);
	cli_retry_start(&r, *c);

	for (;;) {
		st = rrc_options_set_timeout_ms(base, cli_retry_left_ms(&r));

		if (st == RRC_OK) {
			st = rrc_found_joiner(*c, base, host, port, &j);
		}

		joiner_error = j != NULL ? j->server_error : RRC_SRV_NONE;
		voters = j != NULL ? j->voters : 0;

		/* A refusal of the new node is in j; one of the cluster is on the connection. */
		code = joiner_error != RRC_SRV_NONE || st != RRC_ERR_SERVER ? joiner_error
		                                                            : rrc_last_server_error(*c);
		bool listed = st == RRC_ERR_SERVER && joiner_error == RRC_SRV_BUSY;

		if (!(listed || joiner_error == RRC_SRV_NONE) || !cli_retry_on(&r, c, st, code)) {
			break;
		}
	}

	rrc_options_free(base);

	if (st == RRC_ERR_ARG && voters < 2) {
		fprintf(stderr,
		        "rr_cluster: add-node needs a cluster of 2 or more voters (it has %u): nothing was "
		        "changed\n",
		        voters);
		return CLI_EXIT_FAIL;
	}

	if (st == RRC_ERR_SERVER && joiner_error == RRC_SRV_BUSY) {
		fprintf(stderr,
		        "rr_cluster: the cluster still lists %s:%u while the node is forming: its "
		        "drop-node has not applied within the -t limit. Nothing was changed: run add-node "
		        "again in a moment\n",
		        host, (unsigned) port);
		return CLI_EXIT_NOT_TAKEN;
	}

	if (st != RRC_OK) {
		print_refusal("the member list", &node, st, code);
		fprintf(stderr, "  the node %s:%u was not added\n", host, (unsigned) port);
		return cli_result_exit(st, code);
	}

	return 0;
}

static int found_with(const cli_conn_opts_t *conn, const found_node_t *nodes, size_t count,
                      unsigned voters, const rrc_found_settings_t *settings,
                      const rrc_node_addrs_t *addrs, const found_values_t *values, uint32_t wait_s)
{
	rrc_conn_t *conns[RRC_FOUND_NODES_MAX] = {NULL};
	rrc_status_t st[RRC_FOUND_NODES_MAX];
	uint32_t digest = 0;
	size_t failed = 0;
	size_t committed = 0;
	int code = CLI_EXIT_OK;
	rrc_options_t *base = NULL;
	rrc_found_wait_t *wait = NULL;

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
		st[i] = rrc_found_prepare(conns[i], voters, settings, addrs, &digest);

		if (st[i] != RRC_OK) {
			report_refusal("FOUND_PREPARE", &nodes[i], conns[i], st[i]);
			code = worse(code, cli_result_exit(st[i], rrc_last_server_error(conns[i])));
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
			int err = st[i] == RRC_ERR_SERVER ? rrc_last_server_error(conns[i]) : RRC_SRV_NONE;
			int exit_code = cli_result_exit(st[i], err);

			/* A node saves before it answers: only a refusal from before the save rules one out. */
			if (st[i] == RRC_ERR_SERVER && err != RRC_SRV_INTERNAL) {
				abort_all(conns, i, count, nodes);
				fprintf(stderr, "rr_cluster: the founding was aborted: no node committed, nothing "
				                "is saved\n");
			} else {
				/* Either answer leaves the outcome open: a node that saved refuses the abort. */
				(void) rrc_found_abort(conns[i]);
				abort_all(conns, i + 1, count, nodes);
				fprintf(
				    stderr,
				    "rr_cluster: the founding was aborted: node %s:%u may have saved the member "
				    "list, the other nodes saved nothing\n"
				    "  it saved the list if its log says \"the member list of %u nodes is "
				    "saved\" or it no longer answers as forming\n"
				    "  fix: if it did, stop that node and wipe its data folder; then run "
				    "start-cluster again\n",
				    nodes[i].host, (unsigned) nodes[i].port, (unsigned) count);
			}

			close_all(conns, count);
			return exit_code;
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

	st[0] = rrc_options_new(&base);

	if (st[0] == RRC_OK) {
		st[0] = rrc_options_set_tls(base, conn->cert, conn->key, conn->ca);
	}

	if (st[0] == RRC_OK) {
		st[0] = rrc_options_set_server_id(base, conn->server_id);
	}

	if (st[0] == RRC_OK) {
		st[0] = rrc_options_set_timeout_ms(base, conn->timeout_ms);
	}

	if (st[0] == RRC_OK) {
		st[0] = rrc_found_wait(base, addrs, wait_s * 1000u, &wait);
	}

	rrc_options_free(base);

	if (st[0] == RRC_ERR_TIMEOUT && wait != NULL) {
		code = report_wait(nodes, count, wait_s, wait);
		rrc_found_wait_free(wait);
		return code;
	}

	rrc_found_wait_free(wait);

	if (st[0] != RRC_OK) {
		fprintf(stderr, "rr_cluster: cannot wait for the cluster: %s\n", rrc_strerror(st[0]));
		return CLI_EXIT_NOT_FINISHED;
	}

	printf("rr_cluster: the cluster of %u nodes (%u voters) is healthy\n", (unsigned) count,
	       voters);
	printf("  max_frame_bytes = %llu\n  max_inflight_appends = %llu\n  min_voters = %llu\n"
	       "  max_groups = %llu\n",
	       (unsigned long long) values->max_frame_bytes,
	       (unsigned long long) values->max_inflight_appends,
	       (unsigned long long) values->min_voters, (unsigned long long) values->max_groups);
	return 0;
}

/* The library objects of a founding: its settings and its node list. */
static rrc_status_t build_found(const found_node_t *nodes, size_t count,
                                const found_values_t *values, rrc_found_settings_t **settings,
                                rrc_node_addrs_t **addrs)
{
	rrc_status_t st = rrc_found_settings_new(settings);

	if (st == RRC_OK) {
		st = rrc_found_settings_set_max_frame_bytes(*settings, values->max_frame_bytes);
	}

	if (st == RRC_OK) {
		st = rrc_found_settings_set_max_inflight_appends(*settings, values->max_inflight_appends);
	}

	if (st == RRC_OK) {
		st = rrc_found_settings_set_min_voters(*settings, values->min_voters);
	}

	if (st == RRC_OK) {
		st = rrc_found_settings_set_max_groups(*settings, values->max_groups);
	}

	if (st == RRC_OK) {
		st = rrc_node_addrs_new(addrs);
	}

	for (size_t i = 0; st == RRC_OK && i < count; i++) {
		st = rrc_node_addrs_add(*addrs, nodes[i].host, nodes[i].port);
	}

	return st;
}

static int start_cluster(const cli_conn_opts_t *conn, const found_node_t *nodes, size_t count,
                         unsigned voters, const found_values_t *values, uint32_t wait_s)
{
	rrc_found_settings_t *settings = NULL;
	rrc_node_addrs_t *addrs = NULL;
	rrc_status_t built = build_found(nodes, count, values, &settings, &addrs);
	int code = CLI_EXIT_OK;

	if (built != RRC_OK) {
		fprintf(stderr, "rr_cluster: cannot build the founding: %s\n", rrc_strerror(built));
		code = cli_status_exit(built);
	} else {
		code = found_with(conn, nodes, count, voters, settings, addrs, values, wait_s);
	}

	rrc_found_settings_free(settings);
	rrc_node_addrs_free(addrs);
	return code;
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
                     unsigned voters, const found_values_t *settings, uint32_t wait_s)
{
	found_node_t nodes[RRC_FOUND_NODES_MAX];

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
	const char *name;
	char node_host[RRC_NODE_HOST_MAX + 1] = {0};
	uint16_t node_port = 0;
	const char *node_texts[RRC_FOUND_NODES_MAX];
	size_t node_count = 0;
	unsigned voters = 3;
	uint64_t wait_s = HEALTHY_WAIT_DEFAULT_S;
	uint64_t v;
	found_values_t settings;
	int read_only = 0;
	const char *group = NULL;
	unsigned given = 0;
	uint16_t set_key = 0;
	int code;
	int exit_code;

	found_values_default(&settings);

	if (argc == 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
		cluster_usage(stdout, NULL);
		return CLI_EXIT_OK;
	}

	if (argc == 2 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-v") == 0)) {
		cli_print_version("rr_cluster");
		return CLI_EXIT_OK;
	}

	if (argc >= 2 && strcmp(argv[1], "resolve-txn") == 0) {
		return cluster_resolve_txn(argc - 1, argv + 1);
	}

	if (argc < 2) {
		cluster_usage(stderr, NULL);
		return CLI_EXIT_USAGE;
	}

	if (parse_command(argv[1], &cmd) != 0) {
		fprintf(stderr, "rr_cluster: unknown command: %s\n", argv[1]);
		cluster_usage(stderr, NULL);
		return CLI_EXIT_USAGE;
	}

	name = argv[1];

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
			cluster_usage(stdout, name);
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
			cluster_usage(stderr, name);
			return CLI_EXIT_USAGE;
		}
	}

	code = cli_conn_opts_resolve("rr_cluster", &conn);

	if (code != CLI_EXIT_OK) {
		return code;
	}

	if (argc - optind != 0) {
		cluster_usage(stderr, name);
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

	exit_code = cmd == CMD_ADD ? join_step(&conn, &c, node_host, node_port) : 0;

	if (exit_code == 0 && cmd == CMD_SHOW) {
		exit_code = show_settings(&c);
	} else if (exit_code == 0 && cmd == CMD_GROUPS) {
		exit_code = cluster_list_groups(&c);
	} else if (exit_code == 0 && cmd == CMD_TRANSFER) {
		exit_code = cluster_transfer_leader(&c, group, node_count > 0 ? node_host : NULL, node_port,
		                                    cli_timeout_ms(&conn));
	} else if (exit_code == 0 && cmd == CMD_SET) {
		exit_code = set_setting(&c, set_key, &settings);
	} else if (exit_code == 0) {
		exit_code = cmd == CMD_LIST ? list_nodes(&c)
		                            : change_node(&c, cmd, node_host, node_port, read_only);
	}

	rrc_close(c);
	return exit_code;
}
