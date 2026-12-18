/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include "ratchet/client/rr_client.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/log.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/format/record.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "testclient.h"
#include "testcluster.h"
#include "testtime.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "testdata/rr_topic"

/* Run rr_topic with the arguments and return its exit code, or -1 when it did not exit. */
static int run(const char *who, uint16_t port, const char *args)
{
	char cert[160];
	char key[160];
	char ca[160];
	char cmd[1024];
	int st;

	tc_cert_path(who, cert, sizeof(cert));
	tc_key_path(who, key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	snprintf(cmd, sizeof(cmd),
	         "%s %s --host 127.0.0.1 --port %u --cert %s --key %s --ca %s "
	         "--timeout 20 >/dev/null 2>&1",
	         RR_TOPIC_PATH, args, (unsigned) port, cert, key, ca);
	st = system(cmd);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

#define OUT_FILE ROOT "/out.txt"

/* Like run, with the output of the tool in out. */
static int run_out(const char *who, uint16_t port, const char *args, char *out, size_t cap)
{
	char cert[160];
	char key[160];
	char ca[160];
	char cmd[1024];
	int st;

	tc_cert_path(who, cert, sizeof(cert));
	tc_key_path(who, key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	snprintf(cmd, sizeof(cmd),
	         "%s %s --host 127.0.0.1 --port %u --cert %s --key %s --ca %s "
	         "--timeout 20 >" OUT_FILE " 2>/dev/null",
	         RR_TOPIC_PATH, args, (unsigned) port, cert, key, ca);
	st = system(cmd);
	out[0] = '\0';

	FILE *f = fopen(OUT_FILE, "r");

	if (f != NULL) {
		size_t n = fread(out, 1, cap - 1, f);

		out[n] = '\0';
		fclose(f);
	}

	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* Like run, with the error output of the tool in out. */
static int run_err(const char *who, uint16_t port, const char *args, char *out, size_t cap)
{
	char cert[160];
	char key[160];
	char ca[160];
	char cmd[1024];
	int st;

	tc_cert_path(who, cert, sizeof(cert));
	tc_key_path(who, key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	snprintf(cmd, sizeof(cmd),
	         "%s %s --host 127.0.0.1 --port %u --cert %s --key %s --ca %s "
	         "--timeout 20 >/dev/null 2>" OUT_FILE,
	         RR_TOPIC_PATH, args, (unsigned) port, cert, key, ca);
	st = system(cmd);
	out[0] = '\0';

	FILE *f = fopen(OUT_FILE, "r");

	if (f != NULL) {
		size_t n = fread(out, 1, cap - 1, f);

		out[n] = '\0';
		fclose(f);
	}

	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* No connection: only the arguments are checked. */
static int run_plain(const char *args)
{
	char cmd[512];
	int st;

	snprintf(cmd, sizeof(cmd), "%s %s >/dev/null 2>&1", RR_TOPIC_PATH, args);
	st = system(cmd);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static rr_status_t count_visit(const char *name, void *ctx)
{
	if (name[0] >= '0' && name[0] <= '9') {
		(*(int *) ctx)++;
	}

	return RR_OK;
}

static int segment_files(int node, const char *topic)
{
	char dir[160 + RR_TOPIC_NAME_MAX];
	int n = 0;

	snprintf(dir, sizeof(dir), ROOT "/n%d/topics/1/%s", node + 1, topic);

	if (rr_dir_list(dir, count_visit, &n) != RR_OK) {
		return -1;
	}

	return n;
}

static int wait_leader(void)
{
	for (int i = 0; i < rrt_tries(600); i++) {
		if (tc_leader() >= 0) {
			return 0;
		}

		rr_clock_sleep_ms(50);
	}

	return 1;
}

static int test_usage(void)
{
	CHECK(run_plain("") == 2);
	CHECK(run_plain("--help") == 0);
	CHECK(run_plain("nonsense") == 2);
	CHECK(run_plain("create-topic --help") == 0);
	CHECK(run_plain("create-topic") == 2);
	CHECK(run_plain("create-topic a b") == 2);
	CHECK(run_plain("create-topic --partitions 0 a") == 2);
	CHECK(run_plain("create-topic --partitions x a") == 2);
	CHECK(run_plain("create-topic --retention 5x a") == 2);
	CHECK(run_plain("create-topic --max-message-bytes 1mb a") == 2);
	CHECK(run_plain("create-topic --bogus a") == 2);
	CHECK(run_plain("create-topic --group= a") == 2);
	CHECK(run_plain("create-topic --group=g --create-group=g a") == 2);
	CHECK(run_plain("create-topic --port 0 a") == 2);

	/* A name that is fine, with no certificate files. */
	CHECK(run_plain("create-topic a") == 2);
	return 0;
}

static int test_create(void)
{
	int leader;
	uint32_t id = 0;

	CHECK(wait_leader() == 0);
	leader = tc_leader();

	CHECK(run("admin", tc_ports[leader],
	          "create-topic --partitions 2 --retention 7d --segment-bytes 64MB "
	          "--max-message-bytes 2MB --no-encryption orders") == 0);

	for (int i = 0; i < 100 && tc_topic_find(leader, "orders", &id) != RR_OK; i++) {
		rr_clock_sleep_ms(50);
	}

	CHECK(tc_topic_find(leader, "orders", &id) == RR_OK && id == 1);
	CHECK(segment_files(leader, "orders") == 2);

	/* Through a follower: the tool follows the redirect. Forever and 0 are retention values. */
	CHECK(run("admin", tc_ports[(leader + 1) % TC_NODES],
	          "create-topic --retention forever --server-id '" TC_NODE_PREFIX "*' a1") == 0);
	CHECK(tc_topic_find(leader, "a1", &id) == RR_OK);
	CHECK(run("admin", tc_ports[(leader + 1) % TC_NODES],
	          "create-topic --retention 0 --no-encryption payments") == 0);
	CHECK(tc_topic_find(leader, "payments", &id) == RR_OK);

	/* A taken name and a principal with no admin right are refused by the server. */
	CHECK(run("admin", tc_ports[leader], "create-topic orders") == 1);
	CHECK(run("user", tc_ports[leader], "create-topic audit") == 1);
	CHECK(tc_topic_find(leader, "audit", &id) == RR_ERR_NOT_FOUND);

	/* A wrong server id is refused before any request. */
	CHECK(run("admin", tc_ports[leader], "create-topic --server-id " TC_NODE_PREFIX "9 other") ==
	      1);
	return 0;
}

static int test_list(void)
{
	char out[4096];
	int leader = tc_leader();
	uint16_t port = tc_ports[leader];

	/* The bootstrap admin sees every topic, sorted by name. */
	CHECK(run_out("admin", port, "list-topics", out, sizeof(out)) == 0);
	CHECK(strstr(out, "NAME") != NULL && strstr(out, "MESSAGES") != NULL);
	CHECK(strstr(out, "a1") != NULL && strstr(out, "orders") != NULL &&
	      strstr(out, "payments") != NULL);
	CHECK(strstr(out, "a1") < strstr(out, "orders") &&
	      strstr(out, "orders") < strstr(out, "payments"));
	CHECK(strstr(out, "forever") != NULL && strstr(out, "7d") != NULL);

	/* A pattern, and any node answers. */
	CHECK(run_out("admin", port, "list-topics 'o*'", out, sizeof(out)) == 0);
	CHECK(strstr(out, "orders") != NULL && strstr(out, "a1") == NULL &&
	      strstr(out, "payments") == NULL);

	/* A follower applies the entries later than the leader and answers BUSY until then. */
	int rc = 1;

	for (int i = 0; i < 100; i++) {
		rc = run_out("admin", tc_ports[(leader + 1) % TC_NODES],
		             "list-topics --server-id '" TC_NODE_PREFIX "*' '*'", out, sizeof(out));

		if (rc == 0 && strstr(out, "payments") != NULL) {
			break;
		}

		rr_clock_sleep_ms(50);
	}

	CHECK(rc == 0 && strstr(out, "payments") != NULL);

	/* A principal with no rule sees no topic. */
	CHECK(run_out("user", port, "list-topics", out, sizeof(out)) == 0);
	CHECK(strstr(out, "orders") == NULL && strstr(out, "NAME") == NULL);

	/* One topic with all its settings. */
	CHECK(run_out("admin", port, "list-topic orders", out, sizeof(out)) == 0);
	CHECK(strstr(out, "name:              orders") != NULL);
	CHECK(strstr(out, "partitions:        2") != NULL);
	CHECK(strstr(out, "max message bytes: 2MB") != NULL);
	CHECK(strstr(out, "segment bytes:     64MB") != NULL);
	CHECK(strstr(out, "retention:         7d") != NULL);
	CHECK(strstr(out, "group:             default") != NULL);
	CHECK(strstr(out, "encrypted:         no") != NULL);
	CHECK(strstr(out, "messages:          0") != NULL);
	CHECK(strstr(out, "extensions:        -") != NULL);
	CHECK(run_out("admin", port, "list-topics orders", out, sizeof(out)) == 0);
	CHECK(strstr(out, "EXTENSIONS") == NULL);
	CHECK(run("admin", port, "list-topic nosuch") == 1);
	CHECK(run("user", port, "list-topic orders") == 1);
	CHECK(run("admin", port, "list-topic 'o*'") == 2);
	return 0;
}

static int test_list_usage(void)
{
	CHECK(run_plain("list-topics --help") == 0);
	CHECK(run_plain("list-topic --help") == 0);
	CHECK(run_plain("list-topics a b") == 2);
	CHECK(run_plain("list-topic") == 2);
	CHECK(run_plain("list-topic a b") == 2);
	CHECK(run_plain("list-topics --bogus") == 2);
	CHECK(run_plain("list-topics --port 0") == 2);
	return 0;
}

static int test_drop_usage(void)
{
	CHECK(run_plain("drop-topic --help") == 0);
	CHECK(run_plain("drop-topic") == 2);
	CHECK(run_plain("drop-topic a b") == 2);
	CHECK(run_plain("drop-topic --bogus a") == 2);
	CHECK(run_plain("drop-topic --port 0 a") == 2);
	CHECK(run_plain("drop-topic --abort-transactions=1 a") == 2);
	return 0;
}

/* Run with a terminal on standard input that types the line. Returns the exit code or -1. */
static int run_typed(uint16_t port, const char *line, const char *args)
{
	char cert[160];
	char key[160];
	char ca[160];
	char cmd[1536];
	int st;

	tc_cert_path("admin", cert, sizeof(cert));
	tc_key_path("admin", key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	snprintf(cmd, sizeof(cmd),
	         PTY_TYPE_PATH
	         " 'to confirm: ' '%s' %s %s --host 127.0.0.1 --port %u --cert %s --key %s "
	         "--ca %s --timeout 20 >" OUT_FILE " 2>&1",
	         line, RR_TOPIC_PATH, args, (unsigned) port, cert, key, ca);
	st = system(cmd);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* Run typed and check the exit code and that the output has needle. Prints the output when not. */
static int typed_is(uint16_t port, const char *line, const char *args, int code, const char *needle)
{
	char out[4096] = "";
	int rc = run_typed(port, line, args);
	FILE *f = fopen(OUT_FILE, "r");

	if (f != NULL) {
		size_t n = fread(out, 1, sizeof(out) - 1, f);

		out[n] = '\0';
		fclose(f);
	}

	if (rc != code || strstr(out, needle) == NULL) {
		fprintf(stderr, "rr_topic: typed run of '%s' exited %d, wanted %d with '%s'. Output:\n%s\n",
		        args, rc, code, needle, out);
		return 0;
	}

	return 1;
}

/* A sandbox may refuse a pseudo terminal. */
static int pty_works(void)
{
	/* NOLINTNEXTLINE(bugprone-command-processor): a fixed command line, as in the other runs. */
	int st = system(PTY_TYPE_PATH " - - test -t 0 >/dev/null 2>&1");

	return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

/* The object of the last call stays alive until the next: no test holds two. NULL on a failure. */
static rrc_options_t *conn_options(uint16_t port, const char *who)
{
	static rrc_options_t *o;
	char cert[160];
	char key[160];
	char ca[160];

	rrc_options_free(o);
	o = NULL;
	tc_cert_path(who, cert, sizeof(cert));
	tc_key_path(who, key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));

	if (rrc_options_new(&o) != RRC_OK || rrc_options_set_node(o, "127.0.0.1", port) != RRC_OK ||
	    rrc_options_set_tls(o, cert, key, ca) != RRC_OK ||
	    rrc_options_set_timeout_ms(o, 5000) != RRC_OK) {
		rrc_options_free(o);
		o = NULL;
	}

	return o;
}

/* Open a transaction of the user on the topic and leave it open. */
static int stage_message(rrt_client_t *c, uint16_t port, const char *topic)
{
	char cert[160];
	char key[160];
	char ca[160];
	uint8_t body[RR_NET_CLIENT_HELLO_BYTES];
	uint8_t begin[RR_NET_BEGIN_MAX];
	rr_net_begin_t b = {.request_id = 2};
	uint8_t buf[512];
	uint8_t rbody[RR_NET_CLIENT_REPLY_MAX];
	rr_net_client_hello_t h = {RR_NET_CLIENT_VERSION, 0};
	rr_net_publish_t head = {3, RR_NET_PUBLISH_IN_TXN, RR_NET_ACK_COMMIT, 1};
	rr_record_t rec = {0};
	uint8_t type = 0;
	size_t len = 0;
	size_t n = 0;

	tc_cert_path("user", cert, sizeof(cert));
	tc_key_path("user", key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	CHECK(rrt_client_open(c, port, cert, key, ca) == 0);
	rr_net_client_hello_encode(&h, body);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_CLIENT_HELLO, body, sizeof(body)) == 0);
	CHECK(rrt_client_recv_frame(c, &type, rbody, sizeof(rbody), &len) == 0);
	CHECK(type == RR_NET_FRAME_SERVER_HELLO);

	snprintf(b.topic, sizeof(b.topic), "%s", topic);
	CHECK(rr_net_begin_encode(&b, begin, &len) == RR_OK);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_BEGIN, begin, len) == 0);
	CHECK(rrt_client_recv_frame(c, &type, rbody, sizeof(rbody), &len) == 0);
	CHECK(type == RR_NET_FRAME_BEGIN_OK);

	memset(rec.idem_key, 7, RR_IDEM_KEY_BYTES);
	rec.value = (const uint8_t *) "v";
	rec.value_len = 1;
	rr_net_publish_head_encode(&head, buf);
	CHECK(rr_net_publish_msg_encode(topic, &rec, buf + RR_NET_PUBLISH_FIXED,
	                                sizeof(buf) - RR_NET_PUBLISH_FIXED, &n) == RR_OK);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_PUBLISH, buf, RR_NET_PUBLISH_FIXED + n) == 0);
	CHECK(rrt_client_recv_frame(c, &type, rbody, sizeof(rbody), &len) == 0);
	CHECK(type == RR_NET_FRAME_PUBLISH_OK);
	return 0;
}

static int topic_exists(int node, const char *name)
{
	uint32_t id = 0;

	return tc_topic_find(node, name, &id) == RR_OK;
}

static int test_drop(void)
{
	char out[4096];
	int leader = tc_leader();
	uint16_t port = tc_ports[leader];
	rrc_options_t *o = conn_options(port, "admin");
	rrc_conn_t *c = NULL;
	tc_acl_row_t rows[2];
	const rrc_acl_changed_t *done = NULL;
	rrc_acl_list_t *rules = NULL;
	uint64_t version = 0;
	rrt_client_t raw;

	/* Rules for the user: one on the exact name a1 and one on the prefix a*. */
	memset(rows, 0, sizeof(rows));
	rows[0].op = RRC_ACL_ADD;
	snprintf(rows[0].rule.principal, sizeof(rows[0].rule.principal), "%s", TC_USER);
	snprintf(rows[0].rule.topic, sizeof(rows[0].rule.topic), "a1");
	rows[0].rule.actions = RRC_ACL_PUBLISH;
	rows[1] = rows[0];
	snprintf(rows[1].rule.topic, sizeof(rows[1].rule.topic), "a*");
	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(rrc_acl_list(c, NULL, &rules, &version) == RRC_OK);
	rrc_acl_list_free(rules);
	CHECK(tc_acl_change(c, version, rows, 2, &done) == RRC_OK);
	CHECK(tc_wait_allowed(TC_USER, "a1", RRC_ACL_PUBLISH) == 0);
	rrc_close(c);

	/* No --force: it prints the impact and drops nothing. */
	CHECK(run_out("admin", port, "drop-topic payments </dev/null", out, sizeof(out)) == 5);
	CHECK(strstr(out, "active consumers:") != NULL && strstr(out, "messages:") != NULL);
	CHECK(run_err("admin", port, "drop-topic payments </dev/null", out, sizeof(out)) == 5);
	CHECK(strstr(out, "run again with --force") != NULL);
	CHECK(topic_exists(leader, "payments"));

	/* An unknown topic, and a principal with no admin right, even with --force. */
	CHECK(run("admin", port, "drop-topic --force nosuch") == 1);
	CHECK(run("user", port, "drop-topic --force payments") == 1);
	CHECK(topic_exists(leader, "payments"));

	/* An open transaction of the topic refuses the drop, also with --force. */
	CHECK(stage_message(&raw, port, "a1") == 0);
	CHECK(run_out("admin", port, "drop-topic a1 </dev/null", out, sizeof(out)) == 1);
	CHECK(strstr(out, "open transactions:   1") != NULL);
	CHECK(run_err("admin", port, "drop-topic a1 </dev/null", out, sizeof(out)) == 1);
	CHECK(strstr(out, "run again with --abort-transactions --force") != NULL);
	CHECK(run_err("admin", port, "drop-topic --force a1", out, sizeof(out)) == 1);
	CHECK(strstr(out, "run again with --abort-transactions --force") != NULL);
	CHECK(topic_exists(leader, "a1"));

	/* --abort-transactions alone is still a dry run. */
	CHECK(run_err("admin", port, "drop-topic --abort-transactions a1", out, sizeof(out)) == 5);
	CHECK(strstr(out, "the drop aborts 1 open") != NULL);
	CHECK(strstr(out, "run again with --force") != NULL);
	CHECK(topic_exists(leader, "a1"));
	CHECK(run("admin", port, "drop-topic --abort-transactions --force a1") == 0);
	CHECK(!topic_exists(leader, "a1"));
	CHECK(segment_files(leader, "a1") == -1);
	rrt_client_close(&raw);

	/* The exact-name rule went with the topic. The prefix rule stays. */
	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(rrc_acl_list(c, TC_USER, &rules, &version) == RRC_OK);
	CHECK(rrc_acl_list_count(rules) == 1 && strcmp(rrc_acl_list_at(rules, 0)->topic, "a*") == 0);
	rrc_acl_list_free(rules);
	rrc_close(c);

	/* A terminal changes nothing: no question, a name typed at one is not read. */
	if (pty_works()) {
		CHECK(typed_is(port, "payments", "drop-topic payments", 5, "run again with --force"));
		CHECK(topic_exists(leader, "payments"));
	} else {
		fputs("rr_topic: no pseudo terminal here, the run in a terminal is not tested\n", stderr);
	}

	CHECK(run("admin", port, "drop-topic --force payments") == 0);
	CHECK(!topic_exists(leader, "payments"));

	/* Through a follower the tool follows the redirect. */
	CHECK(run("admin", tc_ports[(leader + 1) % TC_NODES],
	          "drop-topic --force --server-id '" TC_NODE_PREFIX "*' orders") == 0);
	CHECK(!topic_exists(leader, "orders"));
	CHECK(run("admin", port, "drop-topic --force orders") == 1);
	return 0;
}

/* A sample is served by a follower, which applies a little after the leader: ask again. */
static int sample_until(const char *who, uint16_t port, const char *args, char *out, size_t cap,
                        const char *needle)
{
	for (int t = 0; t < 100; t++) {
		if (run_out(who, port, args, out, cap) == 0 && strstr(out, needle) != NULL) {
			return 0;
		}

		rr_clock_sleep_ms(100);
	}

	return -1;
}

static int test_sample(void)
{
	char out[4096];
	uint16_t port = tc_ports[tc_leader()];
	rrc_options_t *o = conn_options(port, "admin");
	rrc_conn_t *c = NULL;
	tc_acl_row_t row;
	rrc_acl_list_t *rules = NULL;
	uint64_t version = 0;
	uint8_t id[RRC_ID_BYTES] = {5, 5, 5};

	memset(&row, 0, sizeof(row));
	row.op = RRC_ACL_ADD;
	snprintf(row.rule.principal, sizeof(row.rule.principal), "%s", TC_USER);
	snprintf(row.rule.topic, sizeof(row.rule.topic), "smp*");
	row.rule.actions = RRC_ACL_PUBLISH;
	CHECK(run("admin", port, "create-topic --partitions 1 --no-encryption smp") == 0);
	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(rrc_acl_list(c, NULL, &rules, &version) == RRC_OK);
	rrc_acl_list_free(rules);
	CHECK(tc_acl_change(c, version, &row, 1, NULL) == RRC_OK);
	CHECK(tc_wait_allowed(TC_USER, "smp", RRC_ACL_PUBLISH) == 0);
	rrc_close(c);

	/* Publish alone shows nothing, and neither does admin. */
	CHECK(run("user", port, "sample-topic smp") == 1);
	CHECK(run("admin", port, "sample-topic smp") == 1);

	o = conn_options(port, "admin");
	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(rrc_acl_list(c, NULL, &rules, &version) == RRC_OK);
	rrc_acl_list_free(rules);
	row.rule.actions = RRC_ACL_CONSUME;
	CHECK(tc_acl_change(c, version, &row, 1, NULL) == RRC_OK);
	CHECK(tc_wait_allowed(TC_USER, "smp", RRC_ACL_CONSUME) == 0);
	rrc_close(c);

	/* A topic with no message says so and exits with 0. */
	CHECK(sample_until("user", port, "sample-topic smp", out, sizeof(out), "holds no message") ==
	      0);

	o = conn_options(port, "user");
	CHECK(rrc_connect(o, &c) == RRC_OK);
	rrc_header_t hdrs[] = {{"trace-id", 8, (const uint8_t *) "abc123", 6},
	                       {"bin", 3, (const uint8_t *) "a\x01", 2}};

	CHECK(rrc_publish(c, "smp", id, "key1", 4, "hello\n\x01", 7, hdrs, 2, NULL) == RRC_OK);
	rrc_close(c);

	CHECK(sample_until("user", port, "sample-topic smp", out, sizeof(out), "sequence:     1") == 0);
	CHECK(strstr(out, "sequence:     1") != NULL && strstr(out, "key:          key1") != NULL);
	CHECK(strstr(out, "value size:   7 bytes") != NULL);
	CHECK(strstr(out, "value:        hello\\n\\x01") != NULL);
	CHECK(strstr(out, "message id:   05050500000000000000000000000000") != NULL);
	CHECK(strstr(out, "headers:      2\n    trace-id: abc123\n    bin: a\\x01\n  key:") != NULL);

	CHECK(sample_until("user", port, "sample-topic --raw smp", out, sizeof(out), "hello") == 0);
	CHECK(strcmp(out, "hello\n\x01") == 0);
	/* The key and the headers take 33 bytes of the budget. */
	CHECK(sample_until("user", port, "sample-topic --budget 33 smp", out, sizeof(out),
	                   "not sent") == 0);
	CHECK(strstr(out, "not sent") != NULL && strstr(out, "value size:   7 bytes") != NULL);
	CHECK(strstr(out, "    trace-id: abc123") != NULL);
	CHECK(run("user", port, "sample-topic --raw --budget 33 smp") == 1);
	CHECK(run("user", port, "sample-topic --budget 32 smp") == 1);

	CHECK(run("user", port, "sample-topic nosuch") == 1);
	CHECK(run_plain("sample-topic") == 2);
	CHECK(run_plain("sample-topic --budget 0 smp") == 2);
	return 0;
}

static int test_long_name(void)
{
	char name[RR_TOPIC_NAME_MAX + 1];
	char args[RR_TOPIC_NAME_MAX + 64];
	int leader = tc_leader();
	uint16_t port = tc_ports[leader];

	memset(name, 'n', RR_TOPIC_NAME_MAX);
	name[RR_TOPIC_NAME_MAX] = '\0';

	/* One byte too long is refused before anything is made. */
	snprintf(args, sizeof(args), "create-topic --partitions 1 %s", name);
	CHECK(run("admin", port, args) != 0);
	CHECK(!topic_exists(leader, name));

	/* The longest name works, with its folder and files. */
	name[RR_TOPIC_NAME_MAX - 1] = '\0';
	snprintf(args, sizeof(args), "create-topic --partitions 1 %s", name);
	CHECK(run("admin", port, args) == 0);
	CHECK(topic_exists(leader, name));
	CHECK(segment_files(leader, name) == 1);
	snprintf(args, sizeof(args), "drop-topic --force %s", name);
	CHECK(run("admin", port, args) == 0);
	CHECK(!topic_exists(leader, name));
	CHECK(segment_files(leader, name) == -1);
	return 0;
}

static int test_alter_usage(void)
{
	CHECK(run_plain("alter-topic --help") == 0);
	CHECK(run_plain("alter-topic --retention 1d") == 2);
	CHECK(run_plain("alter-topic a") == 2);
	CHECK(run_plain("alter-topic --retention 1d a b") == 2);
	CHECK(run_plain("alter-topic --retention 5x a") == 2);
	CHECK(run_plain("alter-topic --retention 0 a") == 2);
	CHECK(run_plain("alter-topic --max-message-bytes 0 a") == 2);
	CHECK(run_plain("alter-topic --max-message-bytes 8GB a") == 2);
	CHECK(run_plain("alter-topic --segment-bytes 0 a") == 2);
	CHECK(run_plain("alter-topic --retention 1d 'a*'") == 2);
	CHECK(run_plain("alter-topic --bogus a") == 2);
	CHECK(run_plain("alter-topic --port 0 --retention 1d a") == 2);
	return 0;
}

/* The numbers of the topic; its strings are not kept. */
static int topic_info(uint16_t port, const char *name, rrc_topic_info_t *out)
{
	rrc_options_t *o = conn_options(port, "admin");
	rrc_conn_t *c = NULL;
	rrc_topic_list_t *topics = NULL;

	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(rrc_topic_list(c, name, &topics) == RRC_OK);
	CHECK(rrc_topic_list_count(topics) == 1);
	*out = *rrc_topic_list_at(topics, 0);
	out->name = NULL;
	out->group = NULL;
	out->extensions = NULL;
	rrc_topic_list_free(topics);
	rrc_close(c);
	return 0;
}

#define DAY_MS 86400000ull

static int test_alter(void)
{
	char out[4096];
	int leader = tc_leader();
	uint16_t port = tc_ports[leader];
	rrc_topic_info_t t;

	CHECK(run("admin", port,
	          "create-topic --partitions 1 --retention 7d --segment-bytes 64MB "
	          "--max-message-bytes 2MB alt") == 0);
	CHECK(topic_info(port, "alt", &t) == 0);
	CHECK(t.settings_version == 1 && t.retention_ms == 7 * DAY_MS);

	/* A dry run of a reduction prints it and changes nothing. */
	CHECK(run_out("admin", port, "alter-topic --dry-run --retention 1d alt </dev/null", out,
	              sizeof(out)) == 0);
	CHECK(strstr(out, "(reduction)") != NULL && strstr(out, "dry run") != NULL);
	CHECK(topic_info(port, "alt", &t) == 0);
	CHECK(t.settings_version == 1 && t.retention_ms == 7 * DAY_MS);

	/* A raise applies at once, with no terminal and no --force. */
	CHECK(run("admin", port, "alter-topic --retention 14d --segment-bytes 128MB alt </dev/null") ==
	      0);
	CHECK(topic_info(port, "alt", &t) == 0);
	CHECK(t.settings_version == 2 && t.retention_ms == 14 * DAY_MS &&
	      t.segment_bytes == 128ull * 1024 * 1024);

	/* The same values again change nothing. */
	CHECK(run_out("admin", port, "alter-topic --retention 14d alt </dev/null", out, sizeof(out)) ==
	      0);
	CHECK(strstr(out, "nothing to change") != NULL);
	CHECK(topic_info(port, "alt", &t) == 0 && t.settings_version == 2);

	/* A reduction without --force prints it and changes nothing. */
	CHECK(run_err("admin", port, "alter-topic --retention 1d alt </dev/null", out, sizeof(out)) ==
	      5);
	CHECK(strstr(out, "run again with --force") != NULL);
	CHECK(run("admin", port, "alter-topic --max-message-bytes 1MB alt </dev/null") == 5);
	CHECK(run("admin", port, "alter-topic --segment-bytes 1MB alt </dev/null") == 1);
	CHECK(topic_info(port, "alt", &t) == 0);
	CHECK(t.settings_version == 2 && t.retention_ms == 14 * DAY_MS &&
	      t.max_message_bytes == 2u * 1024 * 1024);

	/* --force applies every reduction in one change. */
	CHECK(run("admin", port,
	          "alter-topic --force --retention 1d --max-message-bytes 1MB --segment-bytes 32MB "
	          "alt") == 0);
	CHECK(topic_info(port, "alt", &t) == 0);
	CHECK(t.settings_version == 3 && t.retention_ms == DAY_MS &&
	      t.max_message_bytes == 1024u * 1024 && t.segment_bytes == 32ull * 1024 * 1024);

	/* For ever is a raise. A finite value after it is a reduction. */
	CHECK(run("admin", port, "alter-topic --retention forever alt </dev/null") == 0);
	CHECK(topic_info(port, "alt", &t) == 0 && t.retention_ms == 0 && t.settings_version == 4);
	CHECK(run("admin", port, "alter-topic --retention 2d alt </dev/null") == 5);
	CHECK(topic_info(port, "alt", &t) == 0 && t.retention_ms == 0);

	/* An unknown topic and a principal with no admin right. */
	CHECK(run("admin", port, "alter-topic --force --retention 1d nosuch") == 1);
	CHECK(run("user", port, "alter-topic --force --retention 1d alt") == 1);
	CHECK(topic_info(port, "alt", &t) == 0 && t.retention_ms == 0);

	/* Through a follower the tool follows the redirect. */
	CHECK(run("admin", tc_ports[(leader + 1) % TC_NODES],
	          "alter-topic --force --server-id '" TC_NODE_PREFIX "*' --retention 3d alt") == 0);
	CHECK(topic_info(port, "alt", &t) == 0 && t.retention_ms == 3 * DAY_MS);

	/* A terminal changes nothing: no question, a name typed at one is not read. */
	if (pty_works()) {
		CHECK(typed_is(port, "alt", "alter-topic --retention 1d alt", 5, "run again with --force"));
		CHECK(topic_info(port, "alt", &t) == 0 && t.retention_ms == 3 * DAY_MS);
	} else {
		fputs("rr_topic: no pseudo terminal here, the run in a terminal is not tested\n", stderr);
	}

	CHECK(run("admin", port, "alter-topic --force --retention 1d alt") == 0);
	CHECK(topic_info(port, "alt", &t) == 0 && t.retention_ms == DAY_MS);
	return 0;
}

static int test_ext_usage(void)
{
	CHECK(run_plain("enable-extension --help") == 0);
	CHECK(run_plain("disable-extension --help") == 0);
	CHECK(run_plain("enable-extension a") == 2);
	CHECK(run_plain("enable-extension") == 2);
	CHECK(run_plain("disable-extension --bogus a e") == 2);
	CHECK(run_plain("enable-extension 'a*' e") == 2);
	CHECK(run_plain("enable-extension --port 0 a e") == 2);
	CHECK(run_plain("enable-extension a e1 e2 e3 e4 e5 e6 e7 e8 e9") == 2);
	CHECK(run_plain("create-topic --extension") == 2);
	CHECK(run_plain("disable-extension --force a e") == 2);
	CHECK(run_plain("enable-extension --force --help") == 0);
	return 0;
}

/* No node has the extension, so every change is refused and a create leaves no topic. */
static int test_ext(void)
{
	char out[4096];
	uint16_t port = tc_ports[tc_leader()];
	rrc_topic_info_t t;

	CHECK(run("admin", port, "create-topic --partitions 1 ext") == 0);
	CHECK(topic_info(port, "ext", &t) == 0 && t.ext_version == 1 && t.extension_count == 0);

	CHECK(run_err("admin", port, "enable-extension --dry-run ext nothere", out, sizeof(out)) == 1);
	CHECK(strstr(out, "has not loaded the extension") != NULL);
	CHECK(run("admin", port, "enable-extension ext nothere") == 1);
	/* --force skips only the member check: this node still has to have the extension. */
	CHECK(run("admin", port, "enable-extension --force ext nothere") == 1);
	CHECK(run("admin", port, "create-topic --force --extension nothere extmade") == 1);
	CHECK(run("admin", port, "disable-extension ext nothere") == 1);
	CHECK(run("admin", port, "enable-extension nosuch nothere") == 1);
	CHECK(run("user", port, "enable-extension ext nothere") == 1);
	CHECK(topic_info(port, "ext", &t) == 0 && t.ext_version == 1);

	CHECK(run("admin", port, "create-topic --extension nothere extmade") == 1);
	CHECK(run("admin", port, "create-topic --extension Bad_Name extmade") == 1);
	CHECK(run("admin", port, "list-topic extmade") == 1);
	return 0;
}

/* 0 when every node uses this max_groups within 20 s. */
static int set_max_groups(uint64_t value)
{
	uint64_t seen = 0;

	for (int i = -1; i < TC_NODES; i++) {
		rrc_options_t *o = conn_options(tc_ports[i < 0 ? 0 : i], "admin");
		rrc_conn_t *c = NULL;

		CHECK(rrc_connect(o, &c) == RRC_OK);

		if (i < 0) {
			CHECK(rrc_set_setting(c, RRC_SETTING_MAX_GROUPS, value, NULL) == RRC_OK);
		}

		for (int t = 0; i >= 0 && t < 200 && seen != value; t++) {
			const rrc_cluster_settings_t *s = NULL;

			CHECK(rrc_cluster_settings(c, &s) == RRC_OK);
			seen = s->max_groups;
			rr_clock_sleep_ms(100);
		}

		rrc_close(c);
		CHECK(i < 0 || seen == value);
		seen = 0;
	}

	return 0;
}

/* --group joins a group, --create-group makes one, and max_groups counts the default group. */
static int test_group(void)
{
	char out[4096];
	uint16_t port = tc_ports[0];
	uint32_t id = 0;

	CHECK(run_err("admin", port, "create-topic --group=billing g1", out, sizeof(out)) == 1);
	CHECK(strstr(out, "no group billing") != NULL);
	CHECK(run_err("admin", port, "create-topic --group=cluster g1", out, sizeof(out)) == 1);
	CHECK(strstr(out, "the cluster group holds no topics") != NULL);
	CHECK(run_err("admin", port, "create-topic --create-group=cluster g1", out, sizeof(out)) == 1);
	CHECK(strstr(out, "the cluster group holds no topics") != NULL);
	CHECK(set_max_groups(1) == 0);
	CHECK(run_err("admin", port, "create-topic --create-group=billing g1", out, sizeof(out)) == 1);
	CHECK(strstr(out, "max_groups = 1") != NULL);
	CHECK(set_max_groups(2) == 0);
	CHECK(run_err("admin", port, "create-topic --create-group=billing g1", out, sizeof(out)) == 0);
	CHECK(strstr(out, "txlog_file_bytes") != NULL);
	CHECK(run_err("admin", port, "create-topic --create-group=billing g2", out, sizeof(out)) == 1);
	CHECK(strstr(out, "the group billing exists") != NULL);
	CHECK(run_err("admin", port, "create-topic --create-group=other g2", out, sizeof(out)) == 1);
	CHECK(strstr(out, "max_groups = 2") != NULL);

	/* A lower limit keeps the group, and a topic can still join it. */
	CHECK(set_max_groups(1) == 0);
	CHECK(run("admin", port, "create-topic --group=billing g2") == 0);
	CHECK(run("admin", port, "create-topic --group=default g3") == 0);
	CHECK(tc_topic_find(0, "g1", &id) == RR_OK);

	/* Only the drop of the last topic warns, with --force too, and the group is gone after it. */
	CHECK(run_err("admin", port, "drop-topic --force g3", out, sizeof(out)) == 0);
	CHECK(strstr(out, "last topic") == NULL);
	CHECK(run_err("admin", port, "drop-topic --force g1", out, sizeof(out)) == 0);
	CHECK(strstr(out, "last topic") == NULL);
	CHECK(run_err("admin", port, "drop-topic --force g2", out, sizeof(out)) == 0);
	CHECK(strstr(out, "last topic of the group billing") != NULL);
	CHECK(strstr(out, "(0 bytes") == NULL);
	CHECK(run_err("admin", port, "create-topic --group=billing g4", out, sizeof(out)) == 1);
	CHECK(strstr(out, "no group billing") != NULL);
	return 0;
}

int main(void)
{
	int rc;

	rr_log_set_level(RR_LOG_ERROR);
	rc = tc_setup(ROOT);

	if (rc == 0) {
		rc = test_usage();
	}

	if (rc == 0) {
		rc = test_list_usage();
	}

	if (rc == 0) {
		rc = test_drop_usage();
	}

	if (rc == 0) {
		rc = test_alter_usage();
	}

	if (rc == 0) {
		rc = test_ext_usage();
	}

	if (rc == 0) {
		rc = tc_start();
	}

	if (rc == 0) {
		rc = test_create();
	}

	if (rc == 0) {
		rc = test_list();
	}

	if (rc == 0) {
		rc = test_drop();
	}

	if (rc == 0) {
		rc = test_alter();
	}

	if (rc == 0) {
		rc = test_ext();
	}

	if (rc == 0) {
		rc = test_sample();
	}

	if (rc == 0) {
		rc = test_long_name();
	}

	if (rc == 0) {
		rc = test_group();
	}

	tc_stop();
	printf(rc == 0 ? "rr_topic: all tests passed\n" : "rr_topic: FAILED\n");
	return rc;
}
