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
	char cmd[1024];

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
	char cmd[1024];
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

static rrc_options_t options(uint16_t port, const char *who)
{
	static char cert[160];
	static char key[160];
	static char ca[160];
	rrc_options_t o = {0};

	tc_cert_path(who, cert, sizeof(cert));
	tc_key_path(who, key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	o.host = "127.0.0.1";
	o.port = port;
	o.cert_file = cert;
	o.key_file = key;
	o.ca_file = ca;
	o.timeout_ms = 5000;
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
	return 0;
}

/* The value comes from a flag, a file or standard input, and the id from either spelling. */
static int test_publish(void)
{
	rrc_options_t o = options(tc_ports[0], "admin");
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
	CHECK(rrc_connect(&o, &a) == RRC_OK);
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
