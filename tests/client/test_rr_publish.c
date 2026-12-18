/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include "ratchet/client/rr_client.h"
#include "ratchet/core/log.h"
#include "ratchet/platform/clock.h"
#include "testcluster.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "testdata/rr_publish"
#define VALUE_FILE ROOT "/value.bin"
#define ID1 "0123456789abcdef0123456789abcdef"
#define ID2 "01234567-89ab-cdef-0123-456789abcd01"
#define ID3 "0123456789ABCDEF0123456789ABCD02"

static int exit_code(int st)
{
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* Run rr_publish as who, with a shell prefix such as a pipe, and return its exit code. */
static int run(const char *who, uint16_t port, const char *prefix, const char *args)
{
	char cert[160];
	char key[160];
	char ca[160];
	char cmd[4096];

	tc_cert_path(who, cert, sizeof(cert));
	tc_key_path(who, key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	snprintf(cmd, sizeof(cmd),
	         "%s%s %s --host 127.0.0.1 --port %u --cert %s --key %s --ca %s --timeout 20 "
	         ">/dev/null 2>&1",
	         prefix, RR_PUBLISH_PATH, args, (unsigned) port, cert, key, ca);
	return exit_code(system(cmd));
}

#define OUT_FILE ROOT "/out.txt"

/* Run rr_publish as who and return its exit code. text gets what it printed. */
static int run_text(const char *who, uint16_t port, const char *args, char *text, size_t cap)
{
	char cert[160];
	char key[160];
	char ca[160];
	char cmd[4096];
	int code;

	tc_cert_path(who, cert, sizeof(cert));
	tc_key_path(who, key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	snprintf(cmd, sizeof(cmd),
	         "%s %s --host 127.0.0.1 --port %u --cert %s --key %s --ca %s --timeout 20 >%s 2>&1",
	         RR_PUBLISH_PATH, args, (unsigned) port, cert, key, ca, OUT_FILE);
	code = exit_code(system(cmd));
	text[0] = '\0';

	FILE *f = fopen(OUT_FILE, "r");

	if (f != NULL) {
		size_t n = fread(text, 1, cap - 1, f);

		text[n] = '\0';
		fclose(f);
	}

	return code;
}

/* No connection: only the arguments are checked. */
static int run_plain(const char *args)
{
	char cmd[512];

	snprintf(cmd, sizeof(cmd), "%s %s </dev/null >/dev/null 2>&1", RR_PUBLISH_PATH, args);
	return exit_code(system(cmd));
}

static int write_file(const char *path, size_t len)
{
	FILE *f = fopen(path, "wb");

	CHECK(f != NULL);

	for (size_t i = 0; i < len; i++) {
		fputc('a' + (int) (i % 26), f);
	}

	CHECK(fclose(f) == 0);
	return 0;
}

/* The object of the last call stays alive until the next: no test holds two. NULL on a failure. */
static rrc_options_t *options(uint16_t port, const char *who)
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

static int create_topic(rrc_conn_t *c, const char *name, const rrc_topic_options_t *t)
{
	for (int i = 0; i < 300; i++) {
		rrc_status_t rc = rrc_topic_create(c, name, t, NULL);

		if (rc == RRC_OK) {
			return 0;
		}

		int code = rc == RRC_ERR_SERVER ? rrc_last_server_error(c) : RRC_SRV_NONE;

		if (rc != RRC_ERR_REDIRECTS && code != RRC_SRV_BUSY && code != RRC_SRV_NO_LEADER) {
			return 1;
		}

		rr_clock_sleep_ms(50);
	}

	return 1;
}

static uint64_t message_count(rrc_conn_t *c, const char *name)
{
	rrc_topic_info_t *t = NULL;
	size_t n = 0;
	uint64_t count = 0;

	if (rrc_topic_list(c, name, &t, &n) == RRC_OK && n == 1) {
		count = t[0].messages;
	}

	rrc_topic_free(t);
	return count;
}

/* Sample the one message of a topic; a follower applies a new rule a little after the leader. */
static int sample_found(rrc_conn_t *c, const char *topic, rrc_sample_t *s)
{
	for (int i = 0; i < 100; i++) {
		rrc_status_t rc = rrc_sample(c, topic, 0, s);

		if (rc == RRC_OK && s->found) {
			return 0;
		}

		rrc_sample_free(s);
		rr_clock_sleep_ms(50);
	}

	return 1;
}

static int same_header(const rrc_sample_t *s, size_t i, const char *name, const char *value)
{
	rrc_header_t h;

	CHECK(rrc_sample_header(s, i, &h) == RRC_OK);
	CHECK(h.name_len == strlen(name) && memcmp(h.name, name, h.name_len) == 0);
	CHECK(h.value_len == strlen(value));
	CHECK(h.value_len == 0 ? h.value == NULL : memcmp(h.value, value, h.value_len) == 0);
	return 0;
}

/* A header refusal exits 1 before connecting, and its error names the rule. */
static int refused(uint16_t port, const char *headers, const char *rule)
{
	char args[2048];
	char text[512];

	snprintf(args, sizeof(args), "--id " ID1 " --value x %s pub_hdr_none", headers);
	CHECK(run_text("user", port, args, text, sizeof(text)) == 1);

	if (strstr(text, rule) == NULL) {
		fprintf(stderr, "rr_publish %s printed: %s\n", headers, text);
		return 1;
	}

	return 0;
}

/* --header=NAME:VALUE splits at the first ':', and the value keeps every byte after it. */
static int test_headers(rrc_conn_t *a, uint16_t port)
{
	char name33[RRC_HEADER_NAME_MAX + 2u];
	char value513[RRC_HEADER_VALUE_MAX + 2u];
	char args[2048];
	rrc_acl_rule_t *rules = NULL;
	size_t count = 0;
	uint64_t version = 0;
	rrc_acl_row_t row = {.op = RRC_ACL_ADD};
	rrc_options_t *o = options(port, "user");
	rrc_conn_t *u = NULL;
	rrc_sample_t s;

	memset(name33, 'n', sizeof(name33) - 1u);
	name33[sizeof(name33) - 1u] = '\0';
	memset(value513, 'v', sizeof(value513) - 1u);
	value513[sizeof(value513) - 1u] = '\0';

	CHECK(create_topic(a, "pub_hdr", NULL) == 0);
	CHECK(create_topic(a, "pub_hdr_none", NULL) == 0);
	CHECK(rrc_acl_list(a, NULL, &rules, &count, &version) == RRC_OK);
	rrc_acl_free(rules);
	snprintf(row.rule.principal, sizeof(row.rule.principal), "%s", TC_USER);
	snprintf(row.rule.topic, sizeof(row.rule.topic), "pub_hdr*");
	row.rule.actions = RRC_ACL_PUBLISH | RRC_ACL_CONSUME;
	CHECK(rrc_acl_change(a, version, &row, 1, NULL) == RRC_OK);
	CHECK(tc_wait_allowed(TC_USER, "pub_hdr", RRC_ACL_CONSUME) == 0);

	/* The longest name and value the server takes: one byte less than name33 and value513. */
	snprintf(args, sizeof(args),
	         "--id " ID1 " --value x --header=a:b --header c:d:e --header=empty: "
	         "--header=url:http://x:8080 --header='sp: lead' --header=%.32s:%.512s pub_hdr",
	         name33, value513);
	CHECK(run("user", port, "", args) == 0);

	CHECK(rrc_connect(o, &u) == RRC_OK);
	CHECK(sample_found(u, "pub_hdr", &s) == 0);
	CHECK(s.header_count == 6);
	CHECK(same_header(&s, 0, "a", "b") == 0);
	CHECK(same_header(&s, 1, "c", "d:e") == 0);
	CHECK(same_header(&s, 2, "empty", "") == 0);
	CHECK(same_header(&s, 3, "url", "http://x:8080") == 0);
	CHECK(same_header(&s, 4, "sp", " lead") == 0);
	value513[RRC_HEADER_VALUE_MAX] = '\0';
	name33[RRC_HEADER_NAME_MAX] = '\0';
	CHECK(same_header(&s, 5, name33, value513) == 0);
	rrc_sample_free(&s);
	name33[RRC_HEADER_NAME_MAX] = 'n';
	value513[RRC_HEADER_VALUE_MAX] = 'v';

	CHECK(refused(port, "--header=:v", "header 1: the name is empty") == 0);
	CHECK(refused(port, "--header=a:1 --header=a/b:v",
	              "header 2: the name a/b has a byte outside") == 0);
	CHECK(refused(port, "--header=rr.x:1", "the name rr.x starts with rr. (any case)") == 0);
	CHECK(refused(port, "--header=RR.X:1", "the name RR.X starts with rr. (any case)") == 0);
	CHECK(refused(port, "--header=trace-id:1 --header=b:2 --header=trace-id:3",
	              "header 3: the name trace-id repeats header 1") == 0);
	CHECK(refused(port, "--header=a:1 --header=Trace-Id:2 --header=trace-id:3",
	              "header 3: the name trace-id repeats header 2") == 0);
	CHECK(refused(port, "--header='a[:1' --header='a{:2'",
	              "header 1: the name a[ has a byte outside") == 0);
	snprintf(args, sizeof(args), "--header=%s:v", name33);
	CHECK(refused(port, args, "header 1: the name is 33 bytes, above the limit of 32") == 0);
	snprintf(args, sizeof(args), "--header=n:%s", value513);
	CHECK(refused(port, args, "header 1: the value is 513 bytes, above the limit of 512") == 0);
	CHECK(refused(port,
	              "--header=a:1 --header=b:2 --header=c:3 --header=d:4 --header=e:5 --header=f:6 "
	              "--header=g:7 --header=h:8 --header=i:9",
	              "9 headers, above the limit of 8") == 0);

	/* Eight is allowed, and nothing refused above reached the topic. */
	CHECK(run("user", port, "",
	          "--id " ID2 " --value x --header=a:1 --header=b:2 --header=c:3 --header=d:4 "
	          "--header=e:5 --header=f:6 --header=g:7 --header=h:8 pub_hdr_none") == 0);
	CHECK(sample_found(u, "pub_hdr_none", &s) == 0);
	CHECK(s.header_count == 8 && s.sequence == 1);
	CHECK(same_header(&s, 7, "h", "8") == 0);
	rrc_sample_free(&s);

	for (int i = 0; i < 100 && message_count(a, "pub_hdr_none") != 1; i++) {
		rr_clock_sleep_ms(50);
	}

	CHECK(message_count(a, "pub_hdr_none") == 1);
	rrc_close(u);
	return 0;
}

static int test_usage(void)
{
	CHECK(write_file(VALUE_FILE, 40) == 0);
	CHECK(run_plain("") == 2);
	CHECK(run_plain("--help") == 0);
	CHECK(run_plain("--value x orders") == 2);
	CHECK(run_plain("--id 0123 --value x orders") == 2);
	CHECK(run_plain("--id 0123456789abcdef0123456789abcdeg --value x orders") == 2);
	CHECK(run_plain("--id 00000000000000000000000000000000 --value x orders") == 2);
	CHECK(run_plain("--id " ID1 "00 --value x orders") == 2);
	CHECK(run_plain("--id " ID1 " --value x") == 2);
	CHECK(run_plain("--id " ID1 " --value x --value-file " VALUE_FILE " orders") == 2);
	CHECK(run_plain("--id " ID1 " --value-file " ROOT "/missing orders") == 2);
	CHECK(run_plain("--id " ID1 " --value x orders extra") == 2);
	CHECK(run_plain("--id " ID1 " --header=trace-id --value x orders") == 2);
	CHECK(run_plain("--id " ID1 " --header -x --value x orders") == 2);
	return 0;
}

/* The value comes from a flag, a file or standard input, and the id from either spelling. */
static int test_publish(void)
{
	rrc_options_t *o = options(tc_ports[0], "admin");
	rrc_conn_t *a = NULL;
	rrc_topic_options_t small = {.max_message_bytes = 16, .encryption = RRC_ENC_OFF};
	rrc_acl_rule_t *rules = NULL;
	size_t count = 0;
	uint64_t version = 0;
	rrc_acl_row_t row = {.op = RRC_ACL_ADD};
	int leader;
	int follower;

	CHECK(wait_leader() == 0);
	leader = tc_leader();
	follower = (leader + 1) % TC_NODES;
	CHECK(rrc_connect(o, &a) == RRC_OK);
	CHECK(create_topic(a, "pub_orders", NULL) == 0);
	CHECK(create_topic(a, "pub_tiny", &small) == 0);

	CHECK(rrc_acl_list(a, NULL, &rules, &count, &version) == RRC_OK);
	rrc_acl_free(rules);
	snprintf(row.rule.principal, sizeof(row.rule.principal), "%s", TC_USER);
	snprintf(row.rule.topic, sizeof(row.rule.topic), "pub_*");
	row.rule.actions = RRC_ACL_PUBLISH;
	CHECK(rrc_acl_change(a, version, &row, 1, NULL) == RRC_OK);
	CHECK(tc_wait_allowed(TC_USER, "pub_orders", RRC_ACL_PUBLISH) == 0);

	CHECK(run("user", tc_ports[leader], "", "--id " ID1 " --value hello pub_orders") == 0);
	CHECK(run("user", tc_ports[follower], "",
	          "--id " ID2 " --message-key k1 --value-file " VALUE_FILE
	          " --server-id '" TC_NODE_PREFIX "*' pub_orders") == 0);
	CHECK(run("user", tc_ports[leader], "printf 'from stdin' | ", "--id " ID3 " pub_orders") == 0);

	/* The same id again says conflict, and nothing is stored. */
	char text[512];

	CHECK(run_text("user", tc_ports[leader], "--id " ID1 " --value again pub_orders", text,
	               sizeof(text)) == 0);
	CHECK(strstr(text, "conflict") != NULL);
	CHECK(run_text("user", tc_ports[leader], "--id " ID1 " --value hello pub_orders", text,
	               sizeof(text)) == 0);
	CHECK(strstr(text, "conflict") != NULL);
	CHECK(run_text("user", tc_ports[follower],
	               "--id 000000000000000000000000000000aa --value x "
	               "--server-id '" TC_NODE_PREFIX "*' pub_orders",
	               text, sizeof(text)) == 0);
	CHECK(strstr(text, "published") != NULL);

	for (int i = 0; i < 100 && message_count(a, "pub_orders") != 4; i++) {
		rr_clock_sleep_ms(50);
	}

	CHECK(message_count(a, "pub_orders") == 4);

	/* The server refuses: an unknown topic, and no publish right for the admin. */
	CHECK(run("user", tc_ports[leader], "", "--id " ID1 " --value x pub_missing") == 1);
	CHECK(run("admin", tc_ports[leader], "", "--id " ID1 " --value x pub_orders") == 1);

	/* The tool checks the topic limit before it sends: key and value above 16 bytes. */
	CHECK(run("user", tc_ports[leader], "",
	          "--id " ID1 " --message-key k --value-file " VALUE_FILE " pub_tiny") == 1);
	CHECK(run("user", tc_ports[leader], "", "--id " ID1 " --message-key k --value ab pub_tiny") ==
	      0);

	/* A wrong server id is refused before any request. */
	CHECK(run("user", tc_ports[leader], "",
	          "--id " ID1 " --value x --server-id " TC_NODE_PREFIX "9 pub_orders") == 1);

	CHECK(test_headers(a, tc_ports[leader]) == 0);
	rrc_close(a);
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
		rc = tc_start();
	}

	if (rc == 0) {
		rc = test_publish();
	}

	tc_stop();
	printf(rc == 0 ? "rr_publish: all tests passed\n" : "rr_publish: FAILED\n");
	return rc;
}
