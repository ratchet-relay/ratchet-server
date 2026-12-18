/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "ratchet/abi/ext.h"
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

#define ROOT "testdata/rr_protobuf"
#define OUT ROOT "/out.txt"
#define FILES ROOT "/files"

static const char *const PB_A = "syntax = \"proto3\";\nmessage R { int32 a = 1; }\n";
static const char *const PB_AB = "syntax = \"proto3\";\nmessage R { int32 a = 1; string b = 2; }\n";
static const char *const PB_STR = "syntax = \"proto3\";\nmessage R { string a = 1; }\n";
static const char *const PB_BAD = "syntax = \"proto3\";\nmessage R { int32 a = ; }\n";

static int write_text(const char *path, const char *text)
{
	FILE *f = fopen(path, "wb");

	if (f == NULL) {
		return -1;
	}

	fputs(text, f);
	return fclose(f);
}

/* Run rr_protobuf as who with the arguments, keep stdout and stderr in OUT. */
static int run(const char *who, uint16_t port, const char *args)
{
	char cert[160];
	char key[160];
	char ca[160];
	char cmd[1536];
	int st;

	tc_cert_path(who, cert, sizeof(cert));
	tc_key_path(who, key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	snprintf(cmd, sizeof(cmd),
	         "%s %s --host 127.0.0.1 --port %u --cert %s --key %s --ca %s "
	         "--timeout 20 >" OUT " 2>&1",
	         RR_PROTOBUF_TOOL_PATH, args, (unsigned) port, cert, key, ca);
	st = system(cmd);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int run_plain(const char *args)
{
	char cmd[512];
	int st;

	snprintf(cmd, sizeof(cmd), "%s %s >" OUT " 2>&1", RR_PROTOBUF_TOOL_PATH, args);
	st = system(cmd);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int output_has(const char *text)
{
	char buf[8192];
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

static int usage_cases(void)
{
	static const char *const cmds[] = {"register-schema",  "list-schemas",  "show-schema",
	                                   "deprecate-schema", "retire-schema", "purge-schema"};

	CHECK(run_plain("--help") == 0 && output_has("register-schema"));
	CHECK(run_plain("") == 2);
	CHECK(run_plain("nonsense") == 2);

	for (int i = 0; i < 6; i++) {
		char args[128];

		snprintf(args, sizeof(args), "%s --help", cmds[i]);
		CHECK(run_plain(args) == 0 && output_has("Usage: rr_protobuf"));
		snprintf(args, sizeof(args), "%s --bogus", cmds[i]);
		CHECK(run_plain(args) == 2);
	}

	CHECK(run_plain("register-schema orders " ROOT "/a.proto") == 2);
	CHECK(run_plain("register-schema --root-message R orders") == 2);
	CHECK(run_plain("register-schema --root-message R 'or*' " ROOT "/a.proto") == 2);
	CHECK(run_plain("list-schemas") == 2);
	CHECK(run_plain("list-schemas a b") == 2);
	CHECK(run_plain("retire-schema orders") == 2);
	CHECK(run_plain("retire-schema orders 0") == 2);
	CHECK(run_plain("retire-schema orders x") == 2);
	CHECK(run_plain("purge-schema orders 4294967296") == 2);
	CHECK(run_plain("show-schema --schema-version=x orders") == 2);
	CHECK(run_plain("register-schema --root-message R orders " ROOT "/a.proto " ROOT "/a.proto") ==
	      2);
	return 0;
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

static int setup_topic(void)
{
	rrc_options_t *o = NULL;
	char cert[160];
	char key[160];
	char ca[160];
	rrc_conn_t *c = NULL;
	tc_acl_row_t rows[2] = {{.op = RRC_ACL_ADD}, {.op = RRC_ACL_ADD}};
	rrc_topic_ext_change_t *ch = NULL;
	uint64_t version = 0;
	rrc_acl_rule_t *rules = NULL;
	size_t count = 0;
	rrc_status_t st = RRC_ERR_REDIRECTS;

	tc_cert_path("admin", cert, sizeof(cert));
	tc_key_path("admin", key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	CHECK(rrc_options_new(&o) == RRC_OK);
	CHECK(rrc_options_set_node(o, "127.0.0.1", tc_ports[0]) == RRC_OK);
	CHECK(rrc_options_set_tls(o, cert, key, ca) == RRC_OK);
	CHECK(rrc_options_set_timeout_ms(o, 5000) == RRC_OK);
	CHECK(rrc_connect(o, &c) == RRC_OK);
	rrc_options_free(o);

	for (int attempt = 0; attempt < 300 && st != RRC_OK; attempt++) {
		tc_topic_t t = {0};

		t.encryption = RRC_ENC_OFF;
		st = tc_topic_create(c, "orders", &t, NULL);

		if (st != RRC_OK) {
			rr_clock_sleep_ms(50);
		}
	}

	CHECK(st == RRC_OK);
	CHECK(tc_topic_create(c, "plain", NULL, NULL) == RRC_OK);
	CHECK(rrc_acl_list(c, NULL, &rules, &count, &version) == RRC_OK);
	rrc_acl_free(rules);
	snprintf(rows[0].rule.principal, sizeof(rows[0].rule.principal), "%s", TC_USER);
	snprintf(rows[1].rule.principal, sizeof(rows[1].rule.principal), "%s", TC_ADMIN);

	for (int i = 0; i < 2; i++) {
		snprintf(rows[i].rule.topic, sizeof(rows[i].rule.topic), "%s", i == 0 ? "orders" : "*");
		rows[i].rule.actions = RRC_ACL_CONSUME;
	}

	CHECK(tc_acl_change(c, version, rows, 2, NULL) == RRC_OK);
	CHECK(tc_wait_allowed(TC_ADMIN, "orders", RRC_ACL_CONSUME) == 0);
	CHECK(rrc_topic_ext_change_new(&ch) == RRC_OK);
	CHECK(rrc_topic_ext_change_set_expected_version(ch, 1) == RRC_OK);
	CHECK(rrc_topic_ext_change_enable(ch, "rr_protobuf") == RRC_OK);
	CHECK(rrc_topic_ext_change_set_force(ch, 1) == RRC_OK);
	CHECK(rrc_topic_ext(c, "orders", ch, 0, NULL) == RRC_OK);
	rrc_topic_ext_change_free(ch);
	rrc_close(c);
	return 0;
}

static int show_cases(uint16_t port)
{
	char buf[256] = {0};
	FILE *f;

	CHECK(run("user", port, "show-schema orders") == 0);
	CHECK(output_has("version: 2") && output_has("root: R") && output_has("// file: ab.proto") &&
	      output_has("string b = 2;"));
	CHECK(mkdir(FILES, 0700) == 0);
	CHECK(run("user", port, "show-schema --schema-version=1 --out " FILES " orders") == 0);
	CHECK(output_has("version: 1") && output_has("file: a.proto"));
	f = fopen(FILES "/a.proto", "rb");
	CHECK(f != NULL);

	size_t got = fread(buf, 1, sizeof(buf) - 1, f);

	fclose(f);
	CHECK(got == strlen(PB_A) && strcmp(buf, PB_A) == 0);
	CHECK(run("user", port, "show-schema --schema-version=1 --out " FILES " orders") == 1);
	CHECK(run("user", port, "show-schema --schema-version=9 orders") == 1 &&
	      output_has("no such version"));
	return 0;
}

static int lifecycle(void)
{
	/* Through a follower: the library follows the redirect to the leader. */
	uint16_t port = tc_ports[(tc_leader() + 1) % TC_NODES];

	CHECK(run("admin", port, "register-schema --root-message R orders " ROOT "/a.proto") == 0);
	CHECK(output_has("1\n"));
	CHECK(run("admin", port, "register-schema --root-message R orders " ROOT "/ab.proto") == 0);
	CHECK(output_has("2\n"));

	/* A schema that breaks a rule, one that does not compile, a missing file, a missing root. */
	CHECK(run("admin", port, "register-schema --root-message R orders " ROOT "/str.proto") == 1);
	CHECK(output_has("refused") && output_has("not compatible"));
	CHECK(run("admin", port, "register-schema --root-message R orders " ROOT "/bad.proto") == 1);
	CHECK(output_has("the schema is refused"));
	CHECK(run("admin", port, "register-schema --root-message R orders " ROOT "/none.proto") == 1);
	CHECK(output_has("cannot open"));
	CHECK(run("admin", port, "register-schema --root-message Z orders " ROOT "/ab.proto") == 1);
	CHECK(run("admin", port,
	          "register-schema --root-message R orders " ROOT "/a.proto " ROOT "/a.proto") == 2);
	CHECK(output_has("two files have the name a.proto"));

	CHECK(run("admin", port, "list-schemas orders") == 0);
	CHECK(output_has("VERSION") && output_has("1        active") && output_has("2        active"));
	CHECK(show_cases(port) == 0);

	/* A user with consume may read and may not change. */
	CHECK(run("user", port, "retire-schema orders 1") == 1 && output_has("denied"));
	CHECK(run("user", port, "list-schemas orders") == 0);
	CHECK(run("admin", port, "deprecate-schema orders 1") == 0);
	CHECK(run("admin", port, "list-schemas orders") == 0 && output_has("1        deprecated"));
	CHECK(run("admin", port, "retire-schema orders 1") == 0);
	CHECK(run("admin", port, "retire-schema orders 1") == 0);
	CHECK(run("admin", port, "deprecate-schema orders 1") == 1 && output_has("refused"));
	CHECK(run("admin", port, "retire-schema orders 9") == 1 && output_has("no such version"));

	/* purge: only a retired version, and its text is gone. */
	CHECK(run("admin", port, "purge-schema orders 2") == 1 && output_has("only a retired"));
	CHECK(run("user", port, "purge-schema orders 1") == 1 && output_has("denied"));
	CHECK(run("admin", port, "purge-schema orders 1") == 0 && output_has("is purged"));
	CHECK(run("admin", port, "show-schema --schema-version=1 orders") == 1 &&
	      output_has("no such version"));
	CHECK(run("admin", port, "list-schemas orders") == 0 && output_has("1        retired"));

	/* A topic without the extension. */
	CHECK(run("admin", port, "list-schemas plain") == 1 && output_has("not enabled"));
	CHECK(run("admin", port, "list-schemas missing") == 1);
	return 0;
}

int main(void)
{
	rr_ext_manager_t *ext = NULL;
	rr_ext_spec_t spec = {.path = EXT_PROTOBUF};
	int rc;

	rr_log_set_level(RR_LOG_ERROR);

	if (rr_ext_load(&spec, 1, NULL, &ext) != RR_OK) {
		fprintf(stderr, "FAIL load of rr_protobuf\n");
		return 1;
	}

	rc = tc_setup(ROOT);

	if (rc == 0) {
		rc = write_text(ROOT "/a.proto", PB_A) != 0 || write_text(ROOT "/ab.proto", PB_AB) != 0 ||
		     write_text(ROOT "/str.proto", PB_STR) != 0 ||
		     write_text(ROOT "/bad.proto", PB_BAD) != 0;
	}

	if (rc == 0) {
		rc = usage_cases();
	}

	if (rc == 0) {
		rc = tc_start();
	}

	if (rc == 0) {
		rc = wait_leader() != 0 || setup_topic() != 0 || lifecycle() != 0;
	}

	tc_stop();
	rr_ext_unload(ext);
	printf(rc == 0 ? "rr_protobuf: all tests passed\n" : "rr_protobuf: FAILED\n");
	return rc;
}
