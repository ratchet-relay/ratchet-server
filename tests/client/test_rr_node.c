#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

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

#define ROOT "testdata/rr_node"
#define OUT ROOT "/out.txt"

/* Run rr_node with the arguments, keep the output in OUT, and return the exit code or -1. */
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
	         "--timeout 20 >" OUT " 2>&1",
	         RR_NODE_PATH, args, (unsigned) port, cert, key, ca);
	st = system(cmd);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int run_plain(const char *args)
{
	char cmd[512];
	int st;

	snprintf(cmd, sizeof(cmd), "%s %s >" OUT " 2>&1", RR_NODE_PATH, args);
	st = system(cmd);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int output_has(const char *text)
{
	char buf[4096];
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

static int membership(void)
{
	char args[128];
	int leader = tc_leader();

	CHECK(leader >= 0);
	snprintf(args, sizeof(args), "drop-node 127.0.0.1 %u", (unsigned) tc_ports[1]);
	CHECK(run("user", tc_ports[1], args) == 2 && output_has("denied"));
	CHECK(tc_start_joiner() == 0);

	/* A read-only member stays non-voting, and promote-node makes it a voter. */
	snprintf(args, sizeof(args), "add-node --read-only 127.0.0.1 %u", (unsigned) tc_ports[3]);
	CHECK(run_admin(args) == 0 && output_has("accepted") && output_has("node id"));
	CHECK(wait_row(3, "read-only"));
	CHECK(run_admin(args) == 2 && output_has("already a member"));
	rr_clock_sleep_ms(2000);
	(void) run_admin("list-nodes");
	CHECK(row_has(3, "read-only"));
	CHECK(run_admin("promote-node 127.0.0.1 9") == 2 && output_has("not a member"));

	snprintf(args, sizeof(args), "promote-node 127.0.0.1 %u", (unsigned) tc_ports[3]);

	for (int t = 0; t < 150; t++) {
		int rc = run_admin(args);

		if (rc == 0) {
			break;
		}

		CHECK(rc == 2 && output_has("caught up"));
		rr_clock_sleep_ms(100);
	}

	CHECK(wait_row(3, "yes"));
	CHECK(run_admin(args) == 0);

	/* The leader cannot be removed. Another member can. */
	char leader_args[128];

	snprintf(leader_args, sizeof(leader_args), "drop-node 127.0.0.1 %u",
	         (unsigned) tc_ports[leader]);
	CHECK(run_admin(leader_args) == 2 && output_has("leader cannot be removed"));
	snprintf(args, sizeof(args), "drop-node 127.0.0.1 %u", (unsigned) tc_ports[3]);

	for (int t = 0; t < 150; t++) {
		int rc = run_admin(args);

		if (rc == 0) {
			break;
		}

		CHECK(rc == 2 && output_has("busy"));
		rr_clock_sleep_ms(100);
	}

	for (int t = 0; t < 150; t++) {
		(void) run_admin("list-nodes");

		if (!row_has(3, "")) {
			return 0;
		}

		rr_clock_sleep_ms(100);
	}

	CHECK(0);
	return 1;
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

int main(void)
{
	int rc;

	rr_log_set_level(RR_LOG_ERROR);
	rc = tc_setup(ROOT);

	if (rc == 0) {
		CHECK(run_plain("--help") == 0);
		CHECK(run_plain("list-nodes --help") == 0);
		CHECK(run_plain("") == 64);
		CHECK(run_plain("nonsense") == 64);
		CHECK(run_plain("list-nodes --bogus") == 64);
		CHECK(run_plain("list-nodes extra") == 64);
		CHECK(run_plain("add-node") == 64);
		CHECK(run_plain("add-node 127.0.0.1") == 64);
		CHECK(run_plain("add-node 4 127.0.0.1 7") == 64);
		CHECK(run_plain("add-node 127.0.0.1 x") == 64);
		CHECK(run_plain("add-node 127.0.0.1 0") == 64);
		CHECK(run_plain("add-node 127.0.0.1 70000") == 64);
		CHECK(run_plain("add-node [::1] 7") == 64);
		CHECK(run_plain("add-node 'a b' 7") == 64);
		CHECK(run_plain("promote-node") == 64);
		CHECK(run_plain("drop-node 127.0.0.1 2 3") == 64);
		CHECK(run_plain("drop-node --read-only 127.0.0.1 4") == 64);
		CHECK(run_plain("promote-node 127.0.0.1 4 --host 127.0.0.1") == 2);
		CHECK(run_plain("list-nodes --host 127.0.0.1") == 2);
		rc = tc_start();
	}

	if (rc == 0) {
		int code = -1;

		CHECK(wait_leader() == 0);

		/* Peers report every 5 s: wait until the table has no unknown row. */
		for (int t = 0; t < 150 && code != 0; t++) {
			code = run("admin", tc_ports[1], "list-nodes");

			if (code != 0) {
				rr_clock_sleep_ms(100);
			}
		}

		CHECK(code == 0);
		CHECK(output_has("leader") && output_has("follower") && output_has("ok"));
		CHECK(!output_has("unknown") && !output_has("unhealthy"));
		CHECK(run("user", tc_ports[0], "list-nodes") == 2);
		rc = membership();
	}

	tc_stop();
	printf(rc == 0 ? "rr_node: all tests passed\n" : "rr_node: FAILED\n");
	return rc;
}
