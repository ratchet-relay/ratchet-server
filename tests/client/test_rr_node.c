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
	}

	tc_stop();
	printf(rc == 0 ? "rr_node: all tests passed\n" : "rr_node: FAILED\n");
	return rc;
}
