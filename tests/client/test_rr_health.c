/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include "fakeserver.h"
#include "ratchet/core/log.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "testcluster.h"
#include "testpki.h"
#include "testport.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "testdata/rr_health"
#define OUT ROOT "/out.txt"

/* Run rr_health with the arguments, keep the output in OUT, and return the exit code or -1. */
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
	         RR_HEALTH_PATH, args, (unsigned) port, cert, key, ca);
	st = system(cmd);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int run_plain(const char *args)
{
	char cmd[512];
	int st;

	snprintf(cmd, sizeof(cmd), "%s %s >" OUT " 2>&1", RR_HEALTH_PATH, args);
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

#ifdef RR_TEST_HOOKS
/* Poll rr_health on node 0 until it exits with code and prints text, up to 30 s. */
static int wait_health(int code, const char *text)
{
	for (int t = 0; t < 300; t++) {
		if (run("admin", tc_ports[0], "") == code && output_has(text)) {
			return 0;
		}

		rr_clock_sleep_ms(100);
	}

	return 1;
}

/* The default group closed on node 0: degraded with the reason and the hint, then ok again. */
static int not_open_phase(void)
{
	rr_server_test_hold_group(tc_srv[0], RR_GROUP_DEFAULT_ID);
	rr_server_test_close_group(tc_srv[0], RR_GROUP_DEFAULT_ID);
	CHECK(wait_health(6, "degraded: group not open\n") == 0);
	CHECK(output_has("rr_health: rr_cluster list-groups shows the group that is not open"));
	rr_server_test_hold_group(tc_srv[0], 0);
	CHECK(wait_health(0, "ok\n") == 0 && !output_has("list-groups"));
	return 0;
}
#endif

#define FAKE ROOT "/fake"

/* A node that takes the request and never answers: exit 3, after the connection. */
static int silent_phase(void)
{
	rrt_ca_t ca;
	fs_t fs = {0};
	char cmd[1024];
	int rc = 1;

	if (rr_dir_create_all(FAKE) == RR_OK && rrt_ca_create(&ca, "rr_health test ca") == 0) {
		rc = rrt_ca_write(&ca, FAKE "/ca.crt");
		rc |= rrt_issue(&ca, TC_USER, FAKE "/user.crt", FAKE "/user.key");
		rc |= rrt_issue(&ca, TC_NODE_PREFIX "fake", FAKE "/server.crt", FAKE "/server.key");
		rrt_ca_free(&ca);
	}

	CHECK(rc == 0);

	static const fs_step_t steps[] = {
	    {.op = FS_ACCEPT},
	    {.op = FS_EXPECT, .type = RR_NET_FRAME_HEALTH},
	    {.op = FS_SLEEP, .ms = 3000},
	    {.op = FS_CLOSE},
	};

	CHECK(fs_listen(&fs) == 0);
	CHECK(fs_start(&fs, FAKE "/server.crt", FAKE "/server.key", FAKE "/ca.crt", steps,
	               sizeof(steps) / sizeof(steps[0])) == 0);
	snprintf(cmd, sizeof(cmd),
	         "%s --host=127.0.0.1 --port=%u --cert=" FAKE "/user.crt --key=" FAKE
	         "/user.key --ca=" FAKE "/ca.crt --timeout=1 >" OUT " 2>&1",
	         RR_HEALTH_PATH, (unsigned) fs.port);

	/* NOLINTNEXTLINE(bugprone-command-processor): a fixed command line, as in the other runs. */
	int st = system(cmd);

	CHECK(fs_join(&fs) == 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 3 && !output_has("cannot connect"));
	return 0;
}

/* A node that answers HEALTH_OK with state and reasons: rr_health exits with code. */
static int reason_phase(uint8_t state, uint8_t reasons, int code)
{
	const uint8_t ok[RR_NET_HEALTH_OK_BYTES] = {1, 0, 0, 0, state, 0, 0, 0, reasons};
	const fs_step_t steps[] = {
	    {.op = FS_ACCEPT},
	    {.op = FS_EXPECT, .type = RR_NET_FRAME_HEALTH},
	    {.op = FS_SEND, .type = RR_NET_FRAME_HEALTH_OK, .data = ok, .len = sizeof(ok)},
	    {.op = FS_END},
	};
	fs_t fs = {0};
	char cmd[1024];

	CHECK(fs_listen(&fs) == 0);
	CHECK(fs_start(&fs, FAKE "/server.crt", FAKE "/server.key", FAKE "/ca.crt", steps,
	               sizeof(steps) / sizeof(steps[0])) == 0);
	snprintf(cmd, sizeof(cmd),
	         "%s --host=127.0.0.1 --port=%u --cert=" FAKE "/user.crt --key=" FAKE
	         "/user.key --ca=" FAKE "/ca.crt --timeout=5 >" OUT " 2>&1",
	         RR_HEALTH_PATH, (unsigned) fs.port);

	/* NOLINTNEXTLINE(bugprone-command-processor): a fixed command line, as in the other runs. */
	int st = system(cmd);

	CHECK(fs_join(&fs) == 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == code);
	return 0;
}

/* A node that lost its cluster group copy: unhealthy with the reason and the repair. */
static int held_out_phase(void)
{
	CHECK(reason_phase(RR_NET_HEALTH_STATE_UNHEALTHY, RR_NET_HEALTH_CLUSTER_HELD_OUT, 7) == 0);
	CHECK(output_has("unhealthy: cluster group copy lost\n"));
	CHECK(output_has("rr_health: drop the node with rr_cluster drop-node, wipe it"));
	return 0;
}

/* A node whose log found the disk full: degraded with the reason and what frees it. */
static int log_full_phase(void)
{
	CHECK(reason_phase(RR_NET_HEALTH_STATE_DEGRADED, RR_NET_HEALTH_LOG_FULL, 6) == 0);
	CHECK(output_has("degraded: log disk full\n"));
	CHECK(output_has("rr_health: free space in txlog_dir; the node resumes the group"));
	CHECK(reason_phase(RR_NET_HEALTH_STATE_DEGRADED,
	                   RR_NET_HEALTH_GROUP_NOT_OPEN | RR_NET_HEALTH_LOG_FULL, 6) == 0);
	CHECK(output_has("degraded: group not open, log disk full\n"));
	return 0;
}

/* A node with no leader for the group: the cause and the fix, and exit 3 (a retry may help). */
static int no_leader_phase(void)
{
	static uint8_t err[RR_NET_ERROR_BYTES];
	rr_net_error_t e = {1, RR_NET_ERR_NO_LEADER};
	/* One request: the probe is not tried again. */
	const fs_step_t steps[] = {
	    {.op = FS_ACCEPT},
	    {.op = FS_EXPECT, .type = RR_NET_FRAME_HEALTH},
	    {.op = FS_SEND, .type = RR_NET_FRAME_ERROR, .data = err, .len = sizeof(err)},
	    {.op = FS_END}};
	size_t n = sizeof(steps) / sizeof(steps[0]);
	fs_t fs = {0};
	char cmd[1024];

	rr_net_error_encode(&e, err);
	CHECK(fs_listen(&fs) == 0);
	CHECK(fs_start(&fs, FAKE "/server.crt", FAKE "/server.key", FAKE "/ca.crt", steps, n) == 0);
	snprintf(cmd, sizeof(cmd),
	         "%s --host=127.0.0.1 --port=%u --cert=" FAKE "/user.crt --key=" FAKE
	         "/user.key --ca=" FAKE "/ca.crt --timeout=5 >" OUT " 2>&1",
	         RR_HEALTH_PATH, (unsigned) fs.port);

	/* NOLINTNEXTLINE(bugprone-command-processor): a fixed command line, as in the other runs. */
	int st = system(cmd);

	CHECK(fs_join(&fs) == 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 3);
	CHECK(output_has("rr_health: no leader for the group of this request: a majority of the "
	                 "group's voters must be up"));
	CHECK(!output_has("redirects"));
	return 0;
}

int main(void)
{
	int rc;

	rr_log_set_level(RR_LOG_ERROR);
	rc = tc_setup(ROOT);

	if (rc == 0) {
		CHECK(run_plain("--help") == 0);
		CHECK(run_plain("--bogus") == 2 && output_has("Usage:"));
		CHECK(run_plain("extra") == 2 && output_has("Usage:"));
		CHECK(run_plain("-v") == 0 && output_has("rr_health "));
		CHECK(run_plain("--version") == 0 && output_has("rr_health "));
		CHECK(run_plain("--host 127.0.0.1") == 2 && !output_has("Usage:"));
		CHECK(run_plain("--host -p 1") == 2 && output_has("--host takes a value"));
		CHECK(silent_phase() == 0);
		CHECK(held_out_phase() == 0);
		CHECK(log_full_phase() == 0);
		CHECK(no_leader_phase() == 0);
		CHECK(run_plain("--cert=none.crt --key=none.key --ca=none.crt") == 1 &&
		      output_has("cannot read the file (--cert = none.crt)"));
		rc = tc_start();
	}

	if (rc == 0) {
		CHECK(wait_leader() == 0);
		CHECK(run("admin", tc_ports[0], "") == 0);
		CHECK(output_has("ok"));
		CHECK(run("admin", rrt_port_reserve(), "") == 3 && output_has("cannot connect"));
		CHECK(run("user", tc_ports[0], "") == 1);
		CHECK(output_has("denied") || output_has("DENIED") || output_has("not allowed"));
		CHECK(run_plain("--help") == 0 && output_has("rr_cluster list-groups shows which group"));
#ifdef RR_TEST_HOOKS
		rc = not_open_phase();
#endif
	}

	tc_stop();
	printf(rc == 0 ? "rr_health: all tests passed\n" : "rr_health: FAILED\n");
	return rc;
}
