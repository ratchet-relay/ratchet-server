/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include "ratchet/client/rr_client.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/log.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/platform/clock.h"
#include "testclient.h"
#include "testcluster.h"
#include "testport.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			show_last_run();                                                                       \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

/* CHECK of a library call that talks to a node: also prints its status and the server error. */
#define CHECK_RRC(conn, call)                                                                      \
	do {                                                                                           \
		rrc_status_t st_ = (call);                                                                 \
		if (st_ != RRC_OK) {                                                                       \
			fprintf(                                                                               \
			    stderr, "FAIL %s:%d %s: %s, server error %s\n", __FILE__, __LINE__, #call,         \
			    rrc_strerror(st_),                                                                 \
			    rrc_server_strerror((conn) != NULL ? rrc_last_server_error(conn) : RRC_SRV_NONE)); \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "testdata/rr_cluster"
#define OUT ROOT "/out.txt"
#define S3 "start-cluster --node=127.0.0.1:1 --node=127.0.0.1:2 --node=127.0.0.1:3"

static int last_exit = -2;
static char last_cmd[1024];

/* Exit code of a system() status, kept for show_last_run. */
static int exit_of(int st)
{
	last_exit = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
	return last_exit;
}

/* Run cmd with system() and keep it for show_last_run. Returns the exit code or -1. */
static int run_cmd(const char *cmd)
{
	snprintf(last_cmd, sizeof(last_cmd), "%s", cmd);
	/* NOLINTNEXTLINE(bugprone-command-processor): a fixed command line, as in the other runs. */
	return exit_of(system(cmd));
}

/* After a failed check: the last rr_cluster run, which can be older than the failed step. */
static void show_last_run(void)
{
	char buf[16384];
	FILE *f = fopen(OUT, "r");
	size_t n = 0;

	if (f != NULL) {
		n = fread(buf, 1, sizeof(buf) - 1, f);
		fclose(f);
	}

	buf[n] = '\0';
	fprintf(stderr, "last rr_cluster run (can be from an earlier step): %s\nexit %d, output:\n%s\n",
	        last_cmd, last_exit, buf);
}

/* Run rr_cluster with the arguments and timeout, keep the output in OUT, return the exit or -1. */
static int run_timeout(const char *who, uint16_t port, const char *args, const char *timeout)
{
	char cert[160];
	char key[160];
	char ca[160];
	char cmd[1024];

	tc_cert_path(who, cert, sizeof(cert));
	tc_key_path(who, key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	snprintf(cmd, sizeof(cmd),
	         "%s %s --host=127.0.0.1 --port=%u --cert=%s --key=%s --ca=%s %s >" OUT " 2>&1",
	         RR_CLUSTER_PATH, args, (unsigned) port, cert, key, ca, timeout);
	return run_cmd(cmd);
}

static int run(const char *who, uint16_t port, const char *args)
{
	return run_timeout(who, port, args, "--timeout=20");
}

/* The same call with the short letters: a space before the value, or none. */
static int run_short(const char *who, uint16_t port, const char *args)
{
	char cert[160];
	char key[160];
	char ca[160];
	char cmd[1024];

	tc_cert_path(who, cert, sizeof(cert));
	tc_key_path(who, key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	snprintf(cmd, sizeof(cmd), "%s %s -H127.0.0.1 -p %u -c %s -k%s -A %s -t 20 >" OUT " 2>&1",
	         RR_CLUSTER_PATH, args, (unsigned) port, cert, key, ca);
	return run_cmd(cmd);
}

/* start-cluster takes its nodes from --node: no --host and no --port. */
static int run_start(const char *who, const char *args)
{
	char cert[160];
	char key[160];
	char ca[160];
	char cmd[1024];

	tc_cert_path(who, cert, sizeof(cert));
	tc_key_path(who, key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	snprintf(cmd, sizeof(cmd),
	         "%s start-cluster %s --cert=%s --key=%s --ca=%s --timeout=20 >" OUT " 2>&1",
	         RR_CLUSTER_PATH, args, cert, key, ca);
	return run_cmd(cmd);
}

static void node_args(char *out, size_t cap, const int *slots, int count)
{
	size_t used = 0;

	out[0] = '\0';

	for (int i = 0; i < count; i++) {
		used += (size_t) snprintf(out + used, cap - used, "%s--node=127.0.0.1:%u", i > 0 ? " " : "",
		                          (unsigned) tc_ports[slots[i]]);
	}
}

static int run_plain(const char *args)
{
	char cmd[512];

	snprintf(cmd, sizeof(cmd), "%s %s >" OUT " 2>&1", RR_CLUSTER_PATH, args);
	return run_cmd(cmd);
}

static int output_has(const char *text)
{
	static char buf[16384];
	FILE *f = fopen(OUT, "r");
	size_t n;

	if (f == NULL) {
		return 0;
	}

	n = fread(buf, 1, sizeof(buf) - 1, f);
	buf[n] = '\0';
	fclose(f);
	return strstr(buf, text) != NULL;
}

/* How many times text is in the last output. */
static int output_count(const char *text)
{
	char buf[8192];
	FILE *f = fopen(OUT, "r");
	size_t n;
	int found = 0;

	if (f == NULL) {
		return 0;
	}

	n = fread(buf, 1, sizeof(buf) - 1, f);
	buf[n] = '\0';
	fclose(f);

	for (const char *p = strstr(buf, text); p != NULL; p = strstr(p + 1, text)) {
		found++;
	}

	return found;
}

/* 1 when the last output has a row for the node at tc_ports[idx] that contains text. */
static int row_has(int idx, const char *text)
{
	char buf[4096];
	char prefix[32];
	FILE *f = fopen(OUT, "r");
	size_t n;

	if (f == NULL) {
		return 0;
	}

	n = fread(buf, 1, sizeof(buf) - 1, f);
	buf[n] = '\0';
	fclose(f);
	snprintf(prefix, sizeof(prefix), "127.0.0.1:%u ", (unsigned) tc_ports[idx]);

	for (char *line = strtok(buf, "\n"); line != NULL; line = strtok(NULL, "\n")) {
		if (strncmp(line, prefix, strlen(prefix)) == 0 && strstr(line, text) != NULL) {
			return 1;
		}
	}

	return 0;
}

/* Poll list-nodes through a follower until the row of the node has text, up to 15 s. */
static int wait_row(int idx, const char *text)
{
	for (int t = 0; t < 150; t++) {
		(void) run("admin", tc_ports[1], "list-nodes");

		if (row_has(idx, text)) {
			return 1;
		}

		rr_clock_sleep_ms(100);
	}

	return 0;
}

static int run_admin(const char *args)
{
	return run("admin", tc_ports[1], args);
}

/* Name an unexpected raw reply, and the leaders now: the tool output that CHECK shows is older. */
static void show_reply(uint8_t type, uint8_t got, const uint8_t *reply, size_t rlen)
{
	rr_net_error_t e;
	rr_net_redirect_t r;
	int leader = tc_leader();

	fprintf(stderr, "raw request type %u got frame type %u", (unsigned) type, (unsigned) got);

	if (got == RR_NET_FRAME_ERROR && rr_net_error_decode(reply, rlen, &e) == RR_OK) {
		fprintf(stderr, ", error code %u", (unsigned) e.code);
	} else if (got == RR_NET_FRAME_REDIRECT && rr_net_redirect_decode(reply, rlen, &r) == RR_OK) {
		fprintf(stderr, ", redirect to %s:%u", r.host, (unsigned) r.port);
	}

	fprintf(stderr, "; default group leader now %u, cluster leader now %u\n",
	        leader >= 0 ? (unsigned) tc_ports[leader] : 0u,
	        tc_cluster_leader() >= 0 ? (unsigned) tc_ports[tc_cluster_leader()] : 0u);
}

static int raw_call(rrt_client_t *c, uint8_t type, const uint8_t *body, size_t len, uint8_t want,
                    uint8_t *reply)
{
	uint8_t got = 0;
	size_t rlen = 0;

	CHECK(rrt_client_send_frame(c, type, body, len) == 0);
	CHECK(rrt_client_recv_frame(c, &got, reply, RR_NET_CLIENT_REPLY_MAX, &rlen) == 0);

	if (got != want) {
		show_reply(type, got, reply, rlen);
	}

	CHECK(got == want);
	return 0;
}

/* Prepare a transaction of one message as the user. *index is the log index in its id. */
static int prepare_one(rrt_client_t *c, uint8_t msg_id, uint8_t id[RR_NET_TXN_ID_BYTES],
                       uint64_t *index)
{
	uint8_t reply[RR_NET_CLIENT_REPLY_MAX];
	uint8_t begin[RR_NET_BEGIN_MAX];
	rr_net_begin_t b = {2, "txn"};
	uint8_t prep[RR_NET_PREPARE_BYTES];
	uint8_t buf[512];
	rr_net_publish_t head = {3, RR_NET_PUBLISH_IN_TXN, RR_NET_ACK_COMMIT, 1};
	rr_record_t rec = {0};
	uint32_t group = 0;
	size_t n = 0;

	CHECK(rr_net_begin_encode(&b, begin, &n) == RR_OK);
	CHECK(raw_call(c, RR_NET_FRAME_BEGIN, begin, n, RR_NET_FRAME_BEGIN_OK, reply) == 0);
	memset(rec.idem_key, msg_id, RR_IDEM_KEY_BYTES);
	rec.value = (const uint8_t *) "v";
	rec.value_len = 1;
	rr_net_publish_head_encode(&head, buf);
	CHECK(rr_net_publish_msg_encode("txn", &rec, buf + RR_NET_PUBLISH_FIXED,
	                                sizeof(buf) - RR_NET_PUBLISH_FIXED, &n) == RR_OK);
	CHECK(raw_call(c, RR_NET_FRAME_PUBLISH, buf, RR_NET_PUBLISH_FIXED + n, RR_NET_FRAME_PUBLISH_OK,
	               reply) == 0);
	rr_net_prepare_encode(4, prep);
	CHECK(raw_call(c, RR_NET_FRAME_PREPARE, prep, sizeof(prep), RR_NET_FRAME_PREPARE_OK, reply) ==
	      0);
	memcpy(id, reply + 4, RR_NET_TXN_ID_BYTES);
	rr_net_txn_id_split(id, &group, index);
	CHECK(group == 1);
	return 0;
}

/* resolve-txn rolls back a prepared transaction, and leaves a committed one alone. */
static int resolve_txn(void)
{
	char cert[160];
	char key[160];
	char ca[160];
	char args[128];
	uint8_t reply[RR_NET_CLIENT_REPLY_MAX];
	uint8_t hello[RR_NET_CLIENT_HELLO_BYTES];
	uint8_t body[RR_NET_COMMIT_BYTES];
	uint8_t id[RR_NET_TXN_ID_BYTES];
	rr_net_client_hello_t h = {RR_NET_CLIENT_VERSION, 0};
	rr_net_txn_ref_t ref = {.request_id = 5};
	rrc_options_t *o = NULL;
	tc_topic_t topic = {.partitions = 1};
	tc_acl_row_t row = {.op = RRC_ACL_ADD};
	rrc_acl_list_t *rules = NULL;
	uint64_t version = 0;
	uint64_t stuck = 0;
	uint64_t done = 0;
	rrc_conn_t *c = NULL;
	rrt_client_t raw;
	int leader = tc_leader();

	CHECK(leader >= 0);
	tc_cert_path("admin", cert, sizeof(cert));
	tc_key_path("admin", key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	CHECK(rrc_options_new(&o) == RRC_OK);
	CHECK(rrc_options_set_node(o, "127.0.0.1", tc_ports[leader]) == RRC_OK);
	CHECK(rrc_options_set_tls(o, cert, key, ca) == RRC_OK);
	CHECK(rrc_options_set_timeout_ms(o, 20000) == RRC_OK);
	CHECK_RRC(c, rrc_connect(o, &c));
	rrc_options_free(o);
	CHECK_RRC(c, tc_topic_create(c, "txn", &topic, NULL));
	snprintf(row.rule.principal, sizeof(row.rule.principal), "%s", TC_USER);
	snprintf(row.rule.topic, sizeof(row.rule.topic), "txn");
	row.rule.actions = RRC_ACL_PUBLISH;
	CHECK_RRC(c, rrc_acl_list(c, NULL, &rules, &version));
	rrc_acl_list_free(rules);
	CHECK_RRC(c, tc_acl_change(c, version, &row, 1, NULL));
	CHECK(tc_wait_allowed(TC_USER, "txn", RRC_ACL_PUBLISH) == 0);
	CHECK(rrc_txn_abort(c, 1, 0) == RRC_ERR_ARG && rrc_txn_abort(c, 0, 1) == RRC_ERR_ARG);
	rrc_close(c);

	tc_cert_path("user", cert, sizeof(cert));
	tc_key_path("user", key, sizeof(key));
	fprintf(stderr, "resolve_txn: raw client to %u, the default group leader at the start\n",
	        (unsigned) tc_ports[leader]);
	CHECK(rrt_client_open(&raw, tc_ports[leader], cert, key, ca) == 0);
	rr_net_client_hello_encode(&h, hello);
	CHECK(raw_call(&raw, RR_NET_FRAME_CLIENT_HELLO, hello, sizeof(hello), RR_NET_FRAME_SERVER_HELLO,
	               reply) == 0);
	CHECK(prepare_one(&raw, 1, id, &stuck) == 0);
	CHECK(prepare_one(&raw, 2, ref.id, &done) == 0);
	rr_net_txn_ref_encode(&ref, body);
	CHECK(raw_call(&raw, RR_NET_FRAME_COMMIT, body, sizeof(body), RR_NET_FRAME_COMMIT_OK, reply) ==
	      0);

	/* No --force: a dry run, nothing is changed. A follower redirects to the leader. */
	uint16_t follower = tc_ports[(leader + 1) % TC_NODES];

	snprintf(args, sizeof(args), "resolve-txn --id=1:%llu --abort </dev/null",
	         (unsigned long long) stuck);
	CHECK(run("admin", follower, args) == 5 && output_has("run again with --force"));
	snprintf(args, sizeof(args), "resolve-txn --id=1:%llu --abort --force",
	         (unsigned long long) stuck);
	CHECK(run("admin", follower, args) == 0 && output_has("rolled back transaction 1:"));
	CHECK(run("admin", follower, args) == 0);
	memcpy(ref.id, id, sizeof(id));
	rr_net_txn_ref_encode(&ref, body);
	CHECK(raw_call(&raw, RR_NET_FRAME_COMMIT, body, sizeof(body), RR_NET_FRAME_ERROR, reply) == 0);

	/* A committed transaction and an id that was never prepared. */
	snprintf(args, sizeof(args), "resolve-txn --id=1:%llu --abort --force",
	         (unsigned long long) done);
	CHECK(run("admin", follower, args) == 1 && output_has("already committed"));
	CHECK(run("admin", follower, "resolve-txn --id=1:999999 --abort --force") == 1 &&
	      output_has("knows no prepared transaction"));
	rrt_client_close(&raw);
	return 0;
}

/* drop-node of slot until the leader accepts it. */
static int drop_until_ok(int slot)
{
	char args[128];

	snprintf(args, sizeof(args), "drop-node --node=127.0.0.1:%u", (unsigned) tc_ports[slot]);

	for (int t = 0; t < 150; t++) {
		int rc = run_admin(args);

		if (rc == 0) {
			return 0;
		}

		/* 8: still not taken when the tool's own retries ran out (-t). */
		CHECK((rc == 8 && output_has("did not take")) ||
		      (rc == 1 && (output_has("busy") || output_has("min_voters") ||
		                   output_has("leader cannot be removed"))));
		rr_clock_sleep_ms(100);
	}

	return 1;
}

/* transfer-leader through node 1; a new leader lacks its peers' answers, so it says ask later. */
static int transfer_when_ready(const char *args, const char *timeout)
{
	int rc = run_timeout("admin", tc_ports[1], args, timeout);

	for (int t = 0; t < 150 && rc == 1 &&
	                (output_has("ask again later") ||
	                 output_has("no other voter of the group is healthy and caught up"));
	     t++) {
		rr_clock_sleep_ms(100);
		rc = run_timeout("admin", tc_ports[1], args, timeout);
	}

	return rc;
}

/* The victim leads billing: drop-node is refused and names the group, until another leads it. */
static int drop_billing_leader(int victim)
{
	char args[128];
	int rc = -1;

	snprintf(args, sizeof(args), "transfer-leader --group=billing --node=127.0.0.1:%u",
	         (unsigned) tc_ports[victim]);
	CHECK(transfer_when_ready(args, "--timeout=20") == 0 && output_has("leads group billing"));
	snprintf(args, sizeof(args), "drop-node --node=127.0.0.1:%u", (unsigned) tc_ports[victim]);

	for (int t = 0; t < 150; t++) {
		rc = run_admin(args);

		if (rc != 3 || (!output_has("busy") && !output_has("min_voters"))) {
			break;
		}

		rr_clock_sleep_ms(100);
	}

	CHECK(rc == 1 && output_has("leader cannot be removed") &&
	      output_has("transfer-leader --group=billing"));
	CHECK(transfer_when_ready("transfer-leader --group=billing", "--timeout=20") == 0 &&
	      output_has("leads group billing"));
	return drop_until_ok(victim);
}

/* Three voters, min_voters 3: drop-node and a higher floor are refused; a lower floor frees it. */
static int floor_phase(void)
{
	char args[128];
	int leader = tc_leader();
	int cluster_leader = tc_cluster_leader();
	int victim = 0;

	CHECK(leader >= 0 && cluster_leader >= 0);

	while (victim == leader || victim == cluster_leader) {
		victim++;
	}

	CHECK(victim < 3);
	int other = victim == 0 ? 1 : 0;

	snprintf(args, sizeof(args), "drop-node --node=127.0.0.1:%u", (unsigned) tc_ports[victim]);
	CHECK(run_admin(args) == 1 && output_has("min_voters = 3") && output_has("add-node"));
	CHECK(run_admin("set-setting --min-voters=4") == 1 && output_has("add-node first"));
	CHECK(run_admin("set-setting --min-voters=2") == 0);
	CHECK(drop_billing_leader(victim) == 0);

	for (int t = 0; t < 150; t++) {
		(void) run("admin", tc_ports[other], "list-nodes");

		if (!row_has(victim, "")) {
			break;
		}

		rr_clock_sleep_ms(100);
	}

	CHECK(!row_has(victim, ""));
	snprintf(args, sizeof(args), "drop-node --node=127.0.0.1:%u", (unsigned) tc_ports[other]);
	CHECK(run("admin", tc_ports[other], args) == 1 && output_has("min_voters = 2"));
	return 0;
}

static int membership(void)
{
	char args[128];
	int leader = tc_leader();

	CHECK(leader >= 0);
	snprintf(args, sizeof(args), "drop-node --node=127.0.0.1:%u", (unsigned) tc_ports[1]);
	CHECK(run("user", tc_ports[1], args) == 1 && output_has("denied"));
	CHECK(tc_start_joiner() == 0);

	/* A read-only member stays non-voting, and promote-node makes it a voter. */
	snprintf(args, sizeof(args), "add-node --read-only --node=127.0.0.1:%u",
	         (unsigned) tc_ports[3]);
	CHECK(run_admin(args) == 0 && output_has("accepted") && output_has("node id"));
	CHECK(tc_wait_joiner_member() == 0);
	CHECK(wait_row(3, "read-only"));
	snprintf(args, sizeof(args), "transfer-leader --group=cluster --node=127.0.0.1:%u",
	         (unsigned) tc_ports[3]);
	CHECK(run_admin(args) == 1 && output_has("not a voter"));
	snprintf(args, sizeof(args), "add-node --read-only --node=127.0.0.1:%u",
	         (unsigned) tc_ports[3]);
	CHECK(run_admin(args) == 1 && output_has("already a member"));
	rr_clock_sleep_ms(2000);
	(void) run_admin("list-nodes");
	CHECK(row_has(3, "read-only"));
	CHECK(run_admin("promote-node --node=127.0.0.1:9") == 1 && output_has("not a member"));

	snprintf(args, sizeof(args), "promote-node --node=127.0.0.1:%u", (unsigned) tc_ports[3]);

	for (int t = 0; t < 150; t++) {
		int rc = run_admin(args);

		if (rc == 0) {
			break;
		}

		CHECK(rc == 1 && output_has("caught up"));
		rr_clock_sleep_ms(100);
	}

	CHECK(wait_row(3, "yes"));
	CHECK(run_admin(args) == 0);

	/* With 4 voters add-node still gives the new node a member list: it only fails to connect. */
	char other[128];

	snprintf(other, sizeof(other), "add-node --node=127.0.0.1:%u", (unsigned) rrt_port_reserve());
	CHECK(run_admin(other) == 3 && !output_has("voters (it has"));

	/* The leader cannot be removed. Another member can. */
	char leader_args[128];

	snprintf(leader_args, sizeof(leader_args), "drop-node --node=127.0.0.1:%u",
	         (unsigned) tc_ports[leader]);
	CHECK(run_admin(leader_args) == 1 && output_has("leader cannot be removed") &&
	      output_has("transfer-leader --group=default"));
#ifdef RR_TEST_HOOKS
	/* via hears nothing of the cluster group, so it still lists node 4 after the drop. */
	int cl = tc_cluster_leader();
	int via = cl == 0 ? 2 : 0;

	CHECK(cl >= 0);
	rr_server_test_cut_group(tc_srv[via], RR_GROUP_CLUSTER_ID, true);
#endif
	snprintf(args, sizeof(args), "drop-node --node=127.0.0.1:%u", (unsigned) tc_ports[3]);

	for (int t = 0; t < 150; t++) {
		int rc = run_admin(args);

		if (rc == 0) {
			break;
		}

		CHECK((rc == 1 && output_has("busy")) || (rc == 8 && output_has("did not take")));
		rr_clock_sleep_ms(100);
	}

#ifdef RR_TEST_HOOKS
	/*
	 * Node 4 starts again forming: add-node through via tries again until -t, then says the drop
	 * has not applied yet: not taken, exit 8.
	 */
	CHECK(tc_restart_joiner() == 0);
	snprintf(args, sizeof(args), "add-node --node=127.0.0.1:%u", (unsigned) tc_ports[3]);

	uint64_t t0 = 0;
	uint64_t t1 = 0;

	CHECK(rr_clock_monotonic_us(&t0) == RR_OK);
	CHECK(run_timeout("admin", tc_ports[via], args, "--timeout=2") == 8 &&
	      output_has("has not applied within the -t limit") && output_has("Nothing was changed"));
	CHECK(rr_clock_monotonic_us(&t1) == RR_OK);
	/* It tried again until the limit: three backoff waits alone are 700 ms. */
	CHECK(t1 - t0 >= 600000u);
	rr_server_test_cut_group(tc_srv[via], RR_GROUP_CLUSTER_ID, false);
#endif

	for (int t = 0; t < 150; t++) {
		(void) run_admin("list-nodes");

		if (!row_has(3, "")) {
			return floor_phase();
		}

		rr_clock_sleep_ms(100);
	}

	CHECK(0);
	return 1;
}

/* Create a topic in a new group through the library: the tool test needs a third group. */
static int make_group(const char *group, const char *topic)
{
	char cert[160];
	char key[160];
	char ca[160];
	rrc_options_t *o = NULL;
	rrc_conn_t *c = NULL;
	tc_topic_t opts = {.group = group, .create_group = 1};
	rrc_status_t st = RRC_ERR_SERVER;

	tc_cert_path("admin", cert, sizeof(cert));
	tc_key_path("admin", key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	CHECK(rrc_options_new(&o) == RRC_OK);
	CHECK(rrc_options_set_node(o, "127.0.0.1", tc_ports[0]) == RRC_OK);
	CHECK(rrc_options_set_tls(o, cert, key, ca) == RRC_OK);
	CHECK_RRC(c, rrc_connect(o, &c));
	rrc_options_free(o);

	int attempt = 0;

	for (; attempt < 300 && st != RRC_OK; attempt++) {
		st = tc_topic_create(c, topic, &opts, NULL);

		if (st != RRC_OK) {
			rr_clock_sleep_ms(50);
		}
	}

	if (st != RRC_OK) {
		fprintf(stderr,
		        "make_group %s, topic %s, through 127.0.0.1:%u: %s, server error %s, %d tries\n",
		        group, topic, (unsigned) tc_ports[0], rrc_strerror(st),
		        rrc_server_strerror(rrc_last_server_error(c)), attempt);
	}

	rrc_close(c);
	CHECK(st == RRC_OK);
	return 0;
}

/* list-groups on a healthy cluster: three groups, each with a leader and its members. */
static int groups_phase(void)
{
	int code = -1;

	CHECK(make_group("billing", "invoices") == 0);

	for (int t = 0; t < 150 && code != 0; t++) {
		code = run("admin", tc_ports[1], "list-groups");

		if (code != 0) {
			rr_clock_sleep_ms(100);
		}
	}

	CHECK(code == 0);
	CHECK(output_has("group cluster: leader 127.0.0.1:") && output_has("group default: leader"));
	CHECK(output_has("group billing: leader 127.0.0.1:") && output_has(", 1 topic, txlog "));
	CHECK(output_has("  ADDRESS") && output_has("  127.0.0.1:") && !output_has("degraded"));
	CHECK(run_short("admin", tc_ports[2], "list-groups") == 0 && output_has("group billing"));
	CHECK(run("user", tc_ports[0], "list-groups") == 1 && output_has("denied"));
	return 0;
}

#ifdef RR_TEST_HOOKS
/* Poll a command on a node until it exits with code and prints text, up to 30 s. */
static int wait_output(int node, const char *args, int code, const char *text)
{
	for (int t = 0; t < 300; t++) {
		if (run("admin", tc_ports[node], args) == code && output_has(text)) {
			return 0;
		}

		rr_clock_sleep_ms(100);
	}

	return 1;
}

static void print_output(void)
{
	char buf[8192];
	FILE *f = fopen(OUT, "r");

	if (f == NULL) {
		return;
	}

	size_t n = fread(buf, 1, sizeof(buf) - 1, f);

	buf[n] = '\0';
	fclose(f);
	fprintf(stderr, "%s\n", buf);
}

/*
 * Poll list-groups on a node until it holds text and the not-open and degraded row counts, up to
 * 30 s. Each group is a separate request, so one output can mix an old and a new health report.
 */
static int wait_not_open(int node, const char *text, int this_rows, int another_rows, int degraded)
{
	for (int t = 0; t < 300; t++) {
		if (run("admin", tc_ports[node], "list-groups") == 6 && output_has(text) &&
		    output_count("this group not open") == this_rows &&
		    output_count("another group not open") == another_rows &&
		    output_count(", degraded") == degraded) {
			return 0;
		}

		rr_clock_sleep_ms(100);
	}

	fprintf(stderr,
	        "list-groups on node %d: %d this, %d another, %d degraded rows, want %d %d %d\n", node,
	        output_count("this group not open"), output_count("another group not open"),
	        output_count(", degraded"), this_rows, another_rows, degraded);
	print_output();
	return 1;
}

/* The slot of the first node row in OUT (list-nodes sorts by id), or -1. */
static int first_row_slot(void)
{
	char buf[4096];
	FILE *f = fopen(OUT, "r");
	size_t n;

	if (f == NULL) {
		return -1;
	}

	n = fread(buf, 1, sizeof(buf) - 1, f);
	buf[n] = '\0';
	fclose(f);

	for (char *line = strtok(buf, "\n"); line != NULL; line = strtok(NULL, "\n")) {
		static const char host[] = "127.0.0.1:";
		char *end = NULL;

		if (strncmp(line, host, sizeof(host) - 1) != 0) {
			continue;
		}

		unsigned long port = strtoul(line + sizeof(host) - 1, &end, 10);

		if (end == line + sizeof(host) - 1 || *end != ' ') {
			continue;
		}

		for (int i = 0; i < TC_NODES; i++) {
			if (tc_ports[i] == port) {
				return i;
			}
		}

		return -1;
	}

	return -1;
}

/* 1 when the node rows in OUT (address, role, voting, health, id) come in rising id order. */
static int ids_ascending(void)
{
	char buf[4096];
	FILE *f = fopen(OUT, "r");
	size_t n;
	long last = 0;
	int rows = 0;

	if (f == NULL) {
		return 0;
	}

	n = fread(buf, 1, sizeof(buf) - 1, f);
	buf[n] = '\0';
	fclose(f);

	for (char *line = strtok(buf, "\n"); line != NULL; line = strtok(NULL, "\n")) {
		const char *p = line;
		char *end = NULL;

		if (strncmp(line, "127.0.0.1:", 10) != 0 && strncmp(line, "(this node)", 11) != 0) {
			continue;
		}

		/* The id is the fifth column; "(this node)" holds one space. */
		p += line[0] == '(' ? 11 : strcspn(line, " ");

		for (int col = 1; col < 4; col++) {
			p += strspn(p, " ");
			p += strcspn(p, " ");
		}

		long id = strtol(p, &end, 10);

		if (end == p || id <= last) {
			return 0;
		}

		last = id;
		rows++;
	}

	return rows == TC_NODES;
}

/* The worst node decides the exit code of list-nodes, not the last row. */
static int first_row_degraded(void)
{
	CHECK(wait_output(0, "list-nodes", 0, "ok") == 0 && ids_ascending());

	int slot = first_row_slot();
	int asker = (slot + 1) % TC_NODES;

	CHECK(slot >= 0);
	rr_server_test_hold_group(tc_srv[slot], 2);
	rr_server_test_close_group(tc_srv[slot], 2);
	CHECK(wait_output(asker, "list-nodes", 6, "a group not open") == 0);
	CHECK(first_row_slot() == slot && row_has(slot, "a group not open"));
	rr_server_test_hold_group(tc_srv[slot], 0);
	CHECK(wait_output(asker, "list-nodes", 0, "ok") == 0 && !output_has("not open"));
	return 0;
}

/* Group billing (id 2) closed on node 0: the tools name the node, the group and the member. */
static int not_open_phase(void)
{
	rr_server_test_hold_group(tc_srv[0], 2);
	rr_server_test_close_group(tc_srv[0], 2);

	/* A node that runs the group: the member row says this group, its other rows say another. */
	CHECK(wait_not_open(1, "this group not open", 1, 2, 1) == 0);
	CHECK(!output_has("not open on this node"));

	/* The node itself: no members for the group, and the group is degraded. */
	CHECK(wait_not_open(0, ", not open on this node, degraded", 0, 2, 1) == 0);

	CHECK(wait_output(1, "list-nodes", 6, "a group not open") == 0);
	CHECK(row_has(0, "degraded") && row_has(0, "a group not open") && !row_has(1, "group not"));

	rr_server_test_hold_group(tc_srv[0], 0);
	CHECK(wait_output(0, "list-nodes", 0, "ok") == 0 && !output_has("not open"));
	CHECK(first_row_degraded() == 0);

	for (int n = 0; n < 2; n++) {
		int code = -1;

		for (int t = 0; t < 300 && code != 0; t++) {
			code = run("admin", tc_ports[n], "list-groups");

			if (code != 0) {
				rr_clock_sleep_ms(100);
			}
		}

		CHECK(code == 0 && !output_has("not open") && !output_has("degraded"));
	}

	/* Right after the reopen the nodes can name different leaders, and the old report can stand. */
	char args[96];

	snprintf(args, sizeof(args), "transfer-leader --group=billing --node=127.0.0.1:%u",
	         (unsigned) tc_ports[0]);
	CHECK(wait_output(1, args, 0, "leads group billing") == 0);
	return 0;
}
#endif

/* Move the leader of each group, by pick and by name; wait until node idx leads the cluster. */
static int transfer_phase(void)
{
	char args[160];
	int from = tc_cluster_leader();
	int to = (from + 1) % TC_NODES;

	CHECK(from >= 0);
	CHECK(run("user", tc_ports[0], "transfer-leader --group=default") == 1 && output_has("denied"));
	CHECK(run_admin("transfer-leader --group=nope") == 1 && output_has("there is no group nope"));
	CHECK(run_admin("transfer-leader --group=billing --node=127.0.0.1:9") == 1 &&
	      output_has("not a member"));
	CHECK(run_admin("transfer-leader --group=billing") == 0 && output_has("leads group billing"));
	CHECK(transfer_when_ready("transfer-leader --group=billing", "") == 0 &&
	      output_has("leads group billing"));

	snprintf(args, sizeof(args), "transfer-leader --group=cluster --node=127.0.0.1:%u",
	         (unsigned) tc_ports[to]);
	CHECK(run("admin", tc_ports[from], args) == 0 && output_has("leads group cluster"));
	CHECK(tc_cluster_leader() == to);
	CHECK(run_short("admin", tc_ports[from], args) == 0 && output_has("leads group cluster"));
	CHECK(run("admin", tc_ports[1], "list-groups") == 0 && !output_has("transfer running"));
	return 0;
}

#ifdef RR_TEST_HOOKS
/* Well under the Raft heartbeat interval, so a leader can reach every follower within each step. */
#define CATCH_UP_STEP_US 50000u

/* A release in one jump would fire every follower's election timer before a heartbeat arrives. */
static void release_clock(uint64_t held_at)
{
	uint64_t moved = 0;
	uint64_t last = held_at;
	uint64_t now = 0;

	/* Each sleep opens a new gap, so stop once one step closes it rather than at zero. */
	while (rr_clock_monotonic_us(&now) == RR_OK) {
		uint64_t step = 2 * (now - last);
		uint64_t gap = now - held_at - moved;

		step = step > CATCH_UP_STEP_US ? CATCH_UP_STEP_US : step;

		if (step >= gap) {
			rr_server_test_clock_advance(gap);
			break;
		}

		rr_server_test_clock_advance(step);
		moved += step;
		last = now;
		rr_clock_sleep_ms(1);
	}

	rr_server_test_clock_hold(false);
}

/* The leader accepts, but the target never hears it and the held clock keeps the transfer open. */
static int transfer_not_finished(void)
{
	char args[160];
	int leader = 0;
	int target = 1;

	snprintf(args, sizeof(args), "transfer-leader --group=billing --node=127.0.0.1:%u",
	         (unsigned) tc_ports[leader]);
	CHECK(wait_output(leader, args, 0, "leads group billing") == 0);
	snprintf(args, sizeof(args), "transfer-leader --group=billing --node=127.0.0.1:%u",
	         (unsigned) tc_ports[target]);
	int code = -1;

	/* Right after a transfer the leader may lack an ok report of the target: it says ask later. */
	for (int t = 0; t < 50 && (code == -1 || (code == 1 && output_has("ask again later"))); t++) {
		if (t > 0) {
			rr_clock_sleep_ms(200);
		}

		uint64_t held_at = 0;

		CHECK(rr_clock_monotonic_us(&held_at) == RR_OK);
		rr_server_test_clock_hold(true);
		rr_server_test_cut_group(tc_srv[target], 2, true);
		code = run_timeout("admin", tc_ports[leader], args, "--timeout=1");
		rr_server_test_cut_group(tc_srv[target], 2, false);
		release_clock(held_at);
	}

	if (code != 4) {
		fprintf(stderr, "transfer-leader exit %d, leader slot %d, target slot %d\n", code, leader,
		        target);
		print_output();
	}

	CHECK(code == 4 && output_has("no new leader of group billing"));
	code = -1;

	for (int t = 0; t < 300 && code != 0; t++) {
		code = run("admin", tc_ports[leader], "list-groups");

		if (code != 0) {
			rr_clock_sleep_ms(100);
		}
	}

	CHECK(code == 0);
	return 0;
}
#endif

/* A stopped voter makes every group degraded, and list-groups exits 6. */
static int degraded_phase(void)
{
	int asker = tc_cluster_leader();
	int victim = -1;
	int code = -1;

	CHECK(asker >= 0);
	CHECK(run("admin", tc_ports[asker], "list-nodes") == 0);

	for (int i = 0; i < TC_NODES && victim < 0; i++) {
		if (i != asker && row_has(i, " yes ")) {
			victim = i;
		}
	}

	CHECK(victim >= 0);

	/* The data groups follow the members that membership() left: wait until each has them all. */
	int members = output_count("\n127.0.0.1:");

	for (int t = 0; t < 150; t++) {
		code = run("admin", tc_ports[asker], "list-groups");
		CHECK(code == 0 || code == 6);

		if (output_count("\n  127.0.0.1:") == 3 * members) {
			break;
		}

		rr_clock_sleep_ms(100);
	}

	CHECK(members >= 2 && output_count("\n  127.0.0.1:") == 3 * members && code == 0);
	code = -1;
	tc_stop_node(victim);

	for (int t = 0; t < 300 && code != 1; t++) {
		code = run("admin", tc_ports[asker], "list-groups");

		if (code != 1) {
			rr_clock_sleep_ms(100);
		}
	}

	CHECK(code == 6 && output_has("group cluster:") && output_has(", degraded"));
	return 0;
}

/* 0 when node commits the list of slots[] with the digest the tool would send and gets MISMATCH. */
static int holds_nothing(int node, const int *slots, int count)
{
	rr_net_found_prepare_t m = {0};
	uint8_t body[RR_NET_FOUND_PREPARE_MAX];
	size_t len = 0;
	char cert[160];
	char key[160];
	char ca[160];
	rrc_options_t *o = NULL;
	rrc_conn_t *c = NULL;
	rrc_status_t st;

	rr_net_settings_default(&m.settings);
	m.request_id = 1;
	m.voters = 3;
	m.count = (uint8_t) count;

	for (int i = 0; i < count; i++) {
		m.nodes[i].port = tc_ports[slots[i]];
		snprintf(m.nodes[i].host, sizeof(m.nodes[i].host), "127.0.0.1");
	}

	CHECK(rr_net_found_prepare_encode(&m, body, &len) == RR_OK);
	tc_cert_path("admin", cert, sizeof(cert));
	tc_key_path("admin", key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	CHECK(rrc_options_new(&o) == RRC_OK);
	CHECK(rrc_options_set_node(o, "127.0.0.1", tc_ports[node]) == RRC_OK);
	CHECK(rrc_options_set_tls(o, cert, key, ca) == RRC_OK);
	CHECK_RRC(c, rrc_connect(o, &c));
	rrc_options_free(o);
	st = rrc_found_commit(c, rr_net_found_digest(body, len));

	if (st != RRC_ERR_SERVER || rrc_last_server_error(c) != RRC_SRV_FOUND_MISMATCH) {
		fprintf(stderr, "found commit on 127.0.0.1:%u: %s, server error %s\n",
		        (unsigned) tc_ports[node], rrc_strerror(st),
		        rrc_server_strerror(rrc_last_server_error(c)));
	}

	CHECK(st == RRC_ERR_SERVER && rrc_last_server_error(c) == RRC_SRV_FOUND_MISMATCH);
	rrc_close(c);
	return 0;
}

/* 1 when node answers with exactly these cluster settings, else 0; say prints why not. */
static int settings_match(int node, uint64_t frame, uint64_t inflight, uint64_t min_voters,
                          bool say)
{
	char cert[160];
	char key[160];
	char ca[160];
	rrc_options_t *o = NULL;
	rrc_conn_t *c = NULL;
	const rrc_cluster_settings_t *s = NULL;

	tc_cert_path("admin", cert, sizeof(cert));
	tc_key_path("admin", key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));

	bool ok = rrc_options_new(&o) == RRC_OK &&
	          rrc_options_set_node(o, "127.0.0.1", tc_ports[node]) == RRC_OK &&
	          rrc_options_set_tls(o, cert, key, ca) == RRC_OK &&
	          rrc_options_set_timeout_ms(o, 20000) == RRC_OK && rrc_connect(o, &c) == RRC_OK;

	rrc_options_free(o);

	if (!ok) {
		if (say) {
			fprintf(stderr, "settings of 127.0.0.1:%u: cannot connect\n",
			        (unsigned) tc_ports[node]);
		}

		rrc_close(c);
		return 0;
	}

	rrc_status_t st = rrc_cluster_settings(c, &s);
	int same = st == RRC_OK && s->max_frame_bytes == frame && s->max_inflight_appends == inflight &&
	           s->min_voters == min_voters;

	if (!same && say && st != RRC_OK) {
		fprintf(stderr, "settings of 127.0.0.1:%u: %s, server error %s\n",
		        (unsigned) tc_ports[node], rrc_strerror(st),
		        rrc_server_strerror(rrc_last_server_error(c)));
	} else if (!same && say) {
		fprintf(stderr,
		        "settings of 127.0.0.1:%u: max_frame_bytes %llu, max_inflight_appends %llu, "
		        "min_voters %llu; want %llu, %llu, %llu\n",
		        (unsigned) tc_ports[node], (unsigned long long) s->max_frame_bytes,
		        (unsigned long long) s->max_inflight_appends, (unsigned long long) s->min_voters,
		        (unsigned long long) frame, (unsigned long long) inflight,
		        (unsigned long long) min_voters);
	}

	rrc_close(c);
	return same;
}

/* 0 when node answers with exactly these cluster settings. */
static int settings_are(int node, uint64_t frame, uint64_t inflight, uint64_t min_voters)
{
	CHECK(settings_match(node, frame, inflight, min_voters, true));
	return 0;
}

/* 0 when every node answers with these settings within 20 s. */
static int settle_settings(int nodes, uint64_t frame, uint64_t inflight, uint64_t min_voters)
{
	for (int i = 0; i < nodes; i++) {
		int ok = 0;

		for (int t = 0; t < 200 && !ok; t++) {
			ok = settings_match(i, frame, inflight, min_voters, t == 199);

			if (!ok) {
				rr_clock_sleep_ms(100);
			}
		}

		CHECK(ok);
	}

	return 0;
}

/* One call of rrc_set_setting. Returns the status, and the server error in *srv. */
static rrc_status_t set_raw(int node, const char *who, uint16_t key, uint64_t value, int *srv)
{
	char cert[160];
	char keyf[160];
	char ca[160];
	rrc_options_t *o = NULL;
	rrc_conn_t *c = NULL;

	tc_cert_path(who, cert, sizeof(cert));
	tc_key_path(who, keyf, sizeof(keyf));
	tc_ca_path(ca, sizeof(ca));

	bool ok = rrc_options_new(&o) == RRC_OK &&
	          rrc_options_set_node(o, "127.0.0.1", tc_ports[node]) == RRC_OK &&
	          rrc_options_set_tls(o, cert, keyf, ca) == RRC_OK &&
	          rrc_options_set_timeout_ms(o, 20000) == RRC_OK && rrc_connect(o, &c) == RRC_OK;

	rrc_options_free(o);

	if (!ok) {
		return RRC_ERR_IO;
	}

	rrc_status_t st = rrc_set_setting(c, key, value, NULL);

	*srv = (int) rrc_last_server_error(c);
	rrc_close(c);
	return st;
}

/* set-setting on the founded cluster: a live change, a change for the next restart, refusals. */
static int set_phase(void)
{
	int srv = 0;

	CHECK(run("admin", tc_ports[3], "set-setting --max-inflight-appends=16") == 0 &&
	      output_has("accepted max_inflight_appends = 16") && !output_has("restart"));
	CHECK(settle_settings(4, 1048576, 16, 2) == 0);

	CHECK(run("admin", tc_ports[2], "set-setting --max-frame-bytes=2MB") == 0 &&
	      output_has("after its next restart"));
	CHECK(run("admin", tc_ports[1], "set-setting --min-voters=3") == 0);
	CHECK(settle_settings(4, 2097152, 16, 3) == 0);

	CHECK(run("user", tc_ports[0], "set-setting --min-voters=2") == 1 && output_has("denied"));
	CHECK(run("admin", tc_ports[0], "set-setting") == 2 && output_has("exactly one"));
	CHECK(run("admin", tc_ports[0], "set-setting --min-voters=2 --max-inflight-appends=3") == 2);
	CHECK(run("admin", tc_ports[0], "set-setting --max-inflight-appends=0") == 2);
	CHECK(run("admin", tc_ports[0], "set-setting --node=127.0.0.1:1 --min-voters=2") == 2);
	CHECK(run("admin", tc_ports[0], "set-setting --read-only --min-voters=2") == 2);

	CHECK(set_raw(0, "admin", RRC_SETTING_MAX_INFLIGHT_APPENDS, 5000, &srv) == RRC_ERR_SERVER &&
	      srv == RRC_SRV_BAD_REQUEST);
	CHECK(set_raw(0, "admin", RRC_SETTING_MAX_FRAME_BYTES, 1024, &srv) == RRC_ERR_SERVER &&
	      srv == RRC_SRV_BAD_REQUEST);
	CHECK(set_raw(0, "admin", RRC_SETTING_MIN_VOTERS, 9, &srv) == RRC_ERR_SERVER &&
	      srv == RRC_SRV_BAD_REQUEST);
	CHECK(set_raw(0, "admin", 99, 1, &srv) == RRC_ERR_SERVER && srv == RRC_SRV_BAD_REQUEST);
	CHECK(set_raw(0, "admin", 0, 1, &srv) == RRC_ERR_ARG);
	CHECK(settle_settings(4, 2097152, 16, 3) == 0);

	/* A learner is no voter: at the floor of 3 no voter can go, but the learner can. */
	for (int slot = 0; slot < 3; slot++) {
		char args[128];

		snprintf(args, sizeof(args), "drop-node --node=127.0.0.1:%u", (unsigned) tc_ports[slot]);
		CHECK(run("admin", tc_ports[3], args) == 1 &&
		      (output_has("min_voters = 3") || output_has("leader cannot be removed")));
	}

	char learner[128];

	snprintf(learner, sizeof(learner), "drop-node --node=127.0.0.1:%u", (unsigned) tc_ports[3]);
	CHECK(run("admin", tc_ports[2], learner) == 0);
	return 0;
}

/* Six forming nodes: refusals, an abort, and a founding of four nodes with three voters. */
static int found_phase(void)
{
	static const int dead_slots[] = {0, 1};
	static const int three[] = {0, 1, 2};
	static const int four[] = {0, 1, 2, 3};
	static const int mixed[] = {0, 4, 5};
	char args[512];
	char extra[64];

	CHECK(tc_start_forming(6) == 0);
	node_args(args, sizeof(args), dead_slots, 2);
	snprintf(extra, sizeof(extra), " --node=127.0.0.1:%u", (unsigned) rrt_port_reserve());
	strncat(args, extra, sizeof(args) - strlen(args) - 1);
	CHECK(run_start("admin", args) == 3 && output_has("cannot connect") &&
	      output_has("no node was changed"));

	node_args(args, sizeof(args), three, 3);
	CHECK(run_start("user", args) == 1 && output_has("denied") && output_has("aborted"));

	node_args(args, sizeof(args), four, 4);
	strncat(args,
	        " --voters=3 --healthy-wait=40 --max-frame-bytes=1MB --max-inflight-appends=9"
	        " --min-voters=2 --max-groups=7",
	        sizeof(args) - strlen(args) - 1);
	CHECK(run_start("admin", args) == 0 && output_has("4 nodes (3 voters) is healthy"));
	CHECK(output_has("max_frame_bytes = 1048576") && output_has("max_inflight_appends = 9") &&
	      output_has("min_voters = 2") && output_has("max_groups = 7"));
	(void) run("admin", tc_ports[1], "list-nodes");
	CHECK(row_has(0, "yes") && row_has(2, "yes") && row_has(3, "read-only"));

	/* Every node, the learner included, reloaded the saved values after its restart. */
	for (int i = 0; i < 4; i++) {
		CHECK(settings_are(i, 1048576, 9, 2) == 0);
	}

	CHECK(run("admin", tc_ports[3], "show-settings") == 0 &&
	      output_has("max_frame_bytes = 1048576") && output_has("min_voters = 2") &&
	      output_has("max_groups = 7"));
	CHECK(run("admin", tc_ports[3], "show-settings --voters=3") == 2);
	CHECK(run("user", tc_ports[3], "show-settings") == 1);
	CHECK(set_phase() == 0);

	node_args(args, sizeof(args), mixed, 3);
	CHECK(run_start("admin", args) == 1 && output_has("already a member") && output_has("aborted"));
	CHECK(holds_nothing(4, mixed, 3) == 0);
	CHECK(holds_nothing(5, mixed, 3) == 0);
	return 0;
}

#ifdef RR_TEST_HOOKS
/* Three forming nodes commit, but no leader proposes the member list: the wait ends first. */
static int not_finished_phase(void)
{
	static const int three[] = {0, 1, 2};
	char args[512];

	CHECK(tc_start_forming(3) == 0);
	rr_server_test_hold_founding(true);
	node_args(args, sizeof(args), three, 3);
	strncat(args, " --healthy-wait=1", sizeof(args) - strlen(args) - 1);

	int code = run_start("admin", args);

	rr_server_test_hold_founding(false);
	CHECK(code == 4 && output_has("not healthy after 1 s") &&
	      output_has("the nodes keep running as members"));
	return 0;
}
#endif

static int wait_leader(void)
{
	for (int i = 0; i < 600; i++) {
		if (tc_leader() >= 0) {
			return 0;
		}

		rr_clock_sleep_ms(50);
	}

	return 1;
}

int main(void)
{
	const char *phase = "tc_setup for the usage checks";
	int rc;

	rr_log_set_level(RR_LOG_ERROR);
	rc = tc_setup(ROOT);

	if (rc == 0) {
		CHECK(run_plain("--help") == 0 && output_has("start-cluster") &&
		      output_has("resolve-txn") && !output_has("--node=HOST:PORT"));
		CHECK(run_plain("-h") == 0 && output_has("COMMAND --help"));
		CHECK(run_plain("start-cluster --help") == 0 && output_has("--healthy-wait=SECONDS") &&
		      output_has("--max-groups=N") && !output_has("list-groups lists"));
		CHECK(run_plain("add-node --help") == 0 && output_has("--read-only") &&
		      output_has("[::1]:7443") && output_has("answers at once"));
		CHECK(run_plain("set-setting --help") == 0 && output_has("--min-voters=N") &&
		      !output_has("--read-only"));
		CHECK(run_plain("nonsense") == 2 && output_has("unknown command: nonsense"));
		CHECK(run_plain("--version") == 0 && output_has("rr_cluster "));
		CHECK(run_plain("-v") == 0 && output_has("rr_cluster "));
		CHECK(run_plain("list-nodes --help") == 0);
		CHECK(run_plain("list-groups --help") == 0 && output_has("List the groups") &&
		      !output_has("--node=HOST:PORT"));
		CHECK(run_plain("list-groups extra") == 2);
		CHECK(run_plain("list-groups --node=127.0.0.1:7") == 2 && output_has("Usage:"));
		CHECK(run_plain("list-groups --voters=3") == 2);
		CHECK(run_plain("list-groups --host 127.0.0.1") == 2);
		CHECK(run_plain("") == 2);
		CHECK(run_plain("list-nodes --bogus") == 2);
		CHECK(run_plain("list-nodes extra") == 2);
		CHECK(run_plain("list-nodes --node=127.0.0.1:7") == 2 && output_has("Usage:"));
		CHECK(run_plain("add-node") == 2);
		CHECK(run_plain("add-node --node=127.0.0.1") == 2);
		CHECK(run_plain("add-node --node=127.0.0.1:x") == 2);
		CHECK(run_plain("add-node --node=127.0.0.1:0") == 2);
		CHECK(run_plain("add-node --node=127.0.0.1:70000") == 2);
		CHECK(run_plain("add-node --node=::1:7") == 2 && output_has("needs brackets"));
		CHECK(run_plain("add-node '--node=a b:7'") == 2);
		CHECK(run_plain("add-node --node=127.0.0.1:7 extra") == 2);
		CHECK(run_plain("promote-node") == 2);
		CHECK(run_plain("drop-node --read-only --node=127.0.0.1:4") == 2);
		CHECK(run_plain("add-node --node --read-only") == 2 && output_has("--node takes a value"));
		CHECK(run_plain("list-nodes --host -p 1") == 2 && output_has("--host takes a value"));
		CHECK(run_plain("list-nodes -H -p 1") == 2 && output_has("-H takes a value"));
		CHECK(run_plain("list-nodes --host 127.0.0.1") == 2 && !output_has("takes a value"));
		CHECK(run_plain("promote-node --node=127.0.0.1:4 --host=127.0.0.1") == 2);
		CHECK(run_plain("list-nodes --host=127.0.0.1") == 2);
		CHECK(run_plain("list-nodes --voters=3") == 2);
		CHECK(run_plain("add-node --node=127.0.0.1:4 --healthy-wait=5") == 2);
		CHECK(run_plain("transfer-leader --help") == 0 && output_has("Move the leader of a group"));
		CHECK(run_plain("transfer-leader") == 2 && output_has("--group=NAME is required"));
		CHECK(run_plain("transfer-leader --group=") == 2 && output_has("1 to 255 bytes"));
		CHECK(run_plain("transfer-leader --group=a --group=b") == 2);
		CHECK(run_plain("transfer-leader --group a") == 2);
		CHECK(run_plain("transfer-leader --group=a --node=127.0.0.1:x") == 2);
		CHECK(run_plain("transfer-leader --group=a --read-only") == 2);
		CHECK(run_plain("list-groups --group=a") == 2);
		CHECK(run_plain("resolve-txn --help") == 0 && output_has("--id=GROUP:INDEX"));
		CHECK(run_plain("resolve-txn --id=1:5") == 2 && output_has("--abort"));
		CHECK(run_plain("resolve-txn --abort") == 2);
		CHECK(run_plain("resolve-txn --id=1:5 --abort") == 5 && output_has("1:5 for good") &&
		      output_has("nothing was rolled back"));
		CHECK(run_plain("resolve-txn --id=5 --abort --force") == 2 && output_has("GROUP:INDEX"));
		CHECK(run_plain("resolve-txn --id=0:5 --abort --force") == 2);
		CHECK(run_plain("resolve-txn --id=1:0 --abort --force") == 2);
		CHECK(run_plain("resolve-txn --id=1:x --abort --force") == 2);
		CHECK(run_plain("start-cluster") == 2 && output_has("at least 3"));
		CHECK(run_plain("start-cluster --node=127.0.0.1:1 --node=127.0.0.1:2") == 2);
		CHECK(run_plain(S3 " --voters=4") == 2 && output_has("must be 3 or 5"));
		CHECK(run_plain(S3 " --voters=5") == 2 && output_has("more than"));
		CHECK(run_plain(S3 " --voters 3") == 2);
		CHECK(run_plain(S3 " --max-frame-bytes=63KB") == 2 && output_has("64KB to 8MB"));
		CHECK(run_plain(S3 " --max-frame-bytes=9MB") == 2);
		CHECK(run_plain(S3 " --max-inflight-appends=0") == 2 && output_has("1 to 1024"));
		CHECK(run_plain(S3 " --max-inflight-appends=1025") == 2);
		CHECK(run_plain(S3 " --min-voters=1") == 2 && output_has("2 to 5"));
		CHECK(run_plain(S3 " --min-voters=6") == 2);
		CHECK(run_plain(S3 " --min-voters=4") == 2 && output_has("more than --voters"));
		CHECK(run_plain("list-nodes --min-voters=2") == 2);
		CHECK(run_plain(S3 " --max-groups=0") == 2 && output_has("1 to 256"));
		CHECK(run_plain(S3 " --max-groups=257") == 2);
		CHECK(run_plain("list-nodes --max-groups=2") == 2);
		CHECK(run_plain(S3 " --healthy-wait=0") == 2 && output_has("1 to 3600"));
		CHECK(run_plain(S3 " --healthy-wait=3601") == 2);
		CHECK(run_plain(S3 " --host=127.0.0.1") == 2 && output_has("does not apply"));
		CHECK(run_plain(S3 " --port=7443") == 2);
		CHECK(run_plain(S3 " --node=127.0.0.1:1") == 2 && output_has("given twice"));
		CHECK(run_plain(S3 " --node=127.0.0.1:x") == 2);
		CHECK(run_plain(S3) == 2 && output_has("--cert, --key and --ca are required"));
		phase = "found_phase";
		rc = found_phase();
		tc_stop();
#ifdef RR_TEST_HOOKS
		if (rc == 0) {
			phase = "tc_setup for not_finished_phase";
			rc = tc_setup(ROOT);
		}

		if (rc == 0) {
			phase = "not_finished_phase";
			rc = not_finished_phase();
			tc_stop();
		}
#endif

		if (rc == 0) {
			phase = "tc_setup for the founded cluster";
			rc = tc_setup(ROOT);
		}

		if (rc == 0) {
			phase = "tc_start of the founded cluster";
			rc = tc_start();
		}
	}

	if (rc == 0) {
		int code = -1;

		CHECK(wait_leader() == 0);

		/* Peers report every 5 s, and node 1 learns the cluster leader late: wait for both. */
		bool settled = false;

		for (int t = 0; t < 150 && !settled; t++) {
			code = run("admin", tc_ports[1], "list-nodes");
			settled = code == 0 && output_has("leader");

			if (!settled) {
				rr_clock_sleep_ms(100);
			}
		}

		CHECK(code == 0);
		CHECK(output_has("leader") && output_has("follower") && output_has("ok"));
		CHECK(!output_has("unknown") && !output_has("unhealthy"));
		CHECK(run_short("admin", tc_ports[1], "list-nodes") == 0 && output_has("follower"));
		CHECK(run("user", tc_ports[0], "list-nodes") == 1);
		CHECK(run("admin", rrt_port_reserve(), "list-nodes") == 3 && output_has("cannot connect"));
		phase = "groups_phase";
		rc = groups_phase();
	}

#ifdef RR_TEST_HOOKS
	if (rc == 0) {
		phase = "not_open_phase";
		rc = not_open_phase();
	}
#endif

	if (rc == 0) {
		phase = "transfer_phase";
		rc = transfer_phase();
	}

#ifdef RR_TEST_HOOKS
	if (rc == 0) {
		phase = "transfer_not_finished";
		rc = transfer_not_finished();
	}
#endif

	if (rc == 0) {
		phase = "resolve_txn";
		rc = resolve_txn();
	}

	if (rc == 0) {
		phase = "membership";
		rc = membership();
	}

	if (rc == 0) {
		phase = "degraded_phase";
		rc = degraded_phase();
	}

	tc_stop();

	if (rc == 0) {
		printf("rr_cluster: all tests passed\n");
	} else {
		printf("rr_cluster: FAILED in %s\n", phase);
	}

	return rc;
}
