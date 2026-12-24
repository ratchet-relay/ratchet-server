/* SPDX-License-Identifier: AGPL-3.0-only */

/*
 * The command-line tools try a request again within -t when the node did not take it (BUSY,
 * STOPPING, NO_LEADER), and never when its outcome is unknown or the node refused it. rr_topic
 * drop-topic runs against a scripted server; rr_health is a probe and tries once. A node that
 * shares no protocol version, or flags the agreed one as deprecated, gets a line on stderr.
 */

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include "fakeserver.h"
#include "ratchet/core/log.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "testcluster.h"
#include "testpki.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "testdata/cli_retry"
#define OUT ROOT "/out.txt"
#define ACCEPT() {FS_ACCEPT, 0, NULL, 0, 0, NULL}
#define REFUSE(data) {FS_REFUSE, 0, (data), sizeof(data), 0, NULL}
#define ANSWER(type, data) {FS_ANSWER, (type), (data), sizeof(data), 0, NULL}
#define EXPECT(type) {FS_EXPECT, (type), NULL, 0, 0, NULL}
#define SEND(type, data, len) {FS_SEND, (type), (data), (len), 0, NULL}
#define CLOSE() {FS_CLOSE, 0, NULL, 0, 0, NULL}
#define SLEEP(ms) {FS_SLEEP, 0, NULL, 0, (ms), NULL}
#define END() {FS_END, 0, NULL, 0, 0, NULL}
#define ERROR_ALL(type, code) {FS_ERROR_ALL, (type), (code), sizeof(code), 0, NULL}
/* A client that stops connects again within a second: one quiet second ends the step. */
#define REFUSE_ALL(data) {FS_REFUSE_ALL, 0, (data), sizeof(data), 1000, NULL}
#define DROP RR_NET_FRAME_TOPIC_DROP
#define STEPS_MAX 40u
#define IDS_MAX 8u

/* Each try is a new request: ids count up from 1 on each connection. */
static uint8_t busy[IDS_MAX + 1u][RR_NET_ERROR_BYTES];
static uint8_t no_leader[IDS_MAX + 1u][RR_NET_ERROR_BYTES];
static uint8_t stopping[IDS_MAX + 1u][RR_NET_ERROR_BYTES];
static uint8_t denied[IDS_MAX + 1u][RR_NET_ERROR_BYTES];
static uint8_t confirm[IDS_MAX + 1u][RR_NET_ERROR_BYTES];
static uint8_t hello_stopping[RR_NET_ERROR_BYTES];
static uint8_t hello_deprecated[RR_NET_SERVER_HELLO_BYTES];
static uint8_t version_refused[RR_NET_VERSION_REFUSED_BYTES];
static uint8_t dry_ok[IDS_MAX + 1u][RR_NET_TOPIC_DROP_OK_FIXED + RR_NET_TOPIC_NAME_BYTES];
static uint8_t real_ok[IDS_MAX + 1u][RR_NET_TOPIC_DROP_OK_FIXED + RR_NET_TOPIC_NAME_BYTES];
static size_t drop_ok_len;

typedef struct run {
	int code;            /* exit code, -1 when the tool did not exit */
	uint64_t elapsed_ms; /* of the whole tool run */
	size_t repeats;      /* what the *_ALL steps answered */
} run_t;

/* Run tool with args against the script; the output goes to OUT. */
static int run_tool(const char *tool, const char *args, const fs_step_t *steps, size_t count,
                    run_t *out)
{
	fs_t fs;
	char cmd[1024];
	uint64_t t0 = 0;
	uint64_t t1 = 0;

	CHECK(fs_listen(&fs) == 0);
	CHECK(fs_start(&fs, ROOT "/server.crt", ROOT "/server.key", ROOT "/ca.crt", steps, count) == 0);
	snprintf(cmd, sizeof(cmd),
	         "%s %s --host=127.0.0.1 --port=%u --cert=" ROOT "/user.crt --key=" ROOT
	         "/user.key --ca=" ROOT "/ca.crt >" OUT " 2>&1",
	         tool, args, (unsigned) fs.port);
	CHECK(rr_clock_monotonic_us(&t0) == RR_OK);

	/* NOLINTNEXTLINE(bugprone-command-processor): a fixed command line, as in the other runs. */
	int st = system(cmd);

	CHECK(rr_clock_monotonic_us(&t1) == RR_OK);
	out->code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
	out->elapsed_ms = (t1 - t0) / 1000u;
	CHECK(fs_join(&fs) == 0);
	out->repeats = atomic_load(&fs.repeats);
	return 0;
}

static int output_has(const char *text)
{
	char buf[4096];
	FILE *f = fopen(OUT, "rb");
	size_t n = 0;

	if (f != NULL) {
		n = fread(buf, 1, sizeof(buf) - 1u, f);
		fclose(f);
	}

	buf[n] = '\0';
	return strstr(buf, text) != NULL;
}

static int output_ends_with(const char *text)
{
	char buf[4096];
	FILE *f = fopen(OUT, "rb");
	size_t n = 0;
	size_t len = strlen(text);

	if (f != NULL) {
		n = fread(buf, 1, sizeof(buf) - 1u, f);
		fclose(f);
	}

	buf[n] = '\0';
	return n >= len && strcmp(buf + n - len, text) == 0;
}

static int show_output_on_fail(int rc)
{
	char buf[4096];
	FILE *f = rc != 0 ? fopen(OUT, "rb") : NULL;

	if (f != NULL) {
		size_t n = fread(buf, 1, sizeof(buf) - 1u, f);

		buf[n] = '\0';
		fprintf(stderr, "last tool output:\n%s", buf);
		fclose(f);
	}

	return rc;
}

/* BUSY, then the answer on the same connection: done, exit 5 as for any dry run. */
static int test_busy_then_ok(void)
{
	const fs_step_t steps[] = {ACCEPT(),
	                           EXPECT(DROP),
	                           SEND(RR_NET_FRAME_ERROR, busy[1], RR_NET_ERROR_BYTES),
	                           EXPECT(DROP),
	                           SEND(RR_NET_FRAME_TOPIC_DROP_OK, dry_ok[2], drop_ok_len),
	                           END()};
	run_t r;

	CHECK(run_tool(RR_TOPIC_PATH, "drop-topic orders", steps, sizeof(steps) / sizeof(steps[0]),
	               &r) == 0);
	CHECK(r.code == 5);
	CHECK(!output_has("deprecated"));
	return 0;
}

/*
 * BUSY on every try with -t 1: tries at 0, about 100, 300 and 700 ms; the next wait (800 ms or
 * more) would end past the limit, so the tool gives up at once rather than wait for it. Exit 8.
 */
static int test_busy_until_limit(void)
{
	static const uint8_t code[2] = {RR_NET_ERR_BUSY, 0};
	const fs_step_t steps[] = {ACCEPT(), ERROR_ALL(DROP, code)};
	run_t r;

	CHECK(run_tool(RR_TOPIC_PATH, "drop-topic --timeout=1 orders", steps,
	               sizeof(steps) / sizeof(steps[0]), &r) == 0);
	CHECK(r.code == 8);
	CHECK(output_has("did not take the request") && output_has("until the -t limit"));
	CHECK(r.repeats >= 3u && r.repeats <= 4u);
	CHECK(r.elapsed_ms < 1000u + 400u);
	return 0;
}

/* NO_LEADER comes back after one request: the tool goes on with a new request. */
static int test_no_leader_then_ok(void)
{
	const fs_step_t steps[] = {ACCEPT(),
	                           EXPECT(DROP),
	                           SEND(RR_NET_FRAME_ERROR, no_leader[1], RR_NET_ERROR_BYTES),
	                           EXPECT(DROP),
	                           SEND(RR_NET_FRAME_TOPIC_DROP_OK, dry_ok[2], drop_ok_len),
	                           END()};
	run_t r;

	CHECK(run_tool(RR_TOPIC_PATH, "drop-topic orders", steps, sizeof(steps) / sizeof(steps[0]),
	               &r) == 0);
	CHECK(r.code == 5);
	return 0;
}

/*
 * STOPPING on a request: a new connection to --host. The node refuses that hello with STOPPING
 * too; the next connection takes the request (ids start again at 1).
 */
static int test_stopping_reconnects(void)
{
	const fs_step_t steps[] = {ACCEPT(),
	                           EXPECT(DROP),
	                           SEND(RR_NET_FRAME_ERROR, stopping[1], RR_NET_ERROR_BYTES),
	                           REFUSE(hello_stopping),
	                           ACCEPT(),
	                           EXPECT(DROP),
	                           SEND(RR_NET_FRAME_TOPIC_DROP_OK, dry_ok[1], drop_ok_len),
	                           END()};
	run_t r;

	CHECK(run_tool(RR_TOPIC_PATH, "drop-topic orders", steps, sizeof(steps) / sizeof(steps[0]),
	               &r) == 0);
	CHECK(r.code == 5);
	return 0;
}

/* The first connect meets a stopping node: tried again, then the request goes through. */
static int test_stopping_hello(void)
{
	const fs_step_t steps[] = {REFUSE(hello_stopping), ACCEPT(), EXPECT(DROP),
	                           SEND(RR_NET_FRAME_TOPIC_DROP_OK, dry_ok[1], drop_ok_len), END()};
	run_t r;

	CHECK(run_tool(RR_TOPIC_PATH, "drop-topic orders", steps, sizeof(steps) / sizeof(steps[0]),
	               &r) == 0);
	CHECK(r.code == 5);
	return 0;
}

/* A node that stays stopping past -t: exit 8 on the connect, with the reason. */
static int test_stopping_hello_until_limit(void)
{
	const fs_step_t steps[] = {REFUSE_ALL(hello_stopping)};
	run_t r;

	CHECK(run_tool(RR_TOPIC_PATH, "drop-topic --timeout=1 orders", steps,
	               sizeof(steps) / sizeof(steps[0]), &r) == 0);
	CHECK(r.code == 8);
	CHECK(output_has("cannot connect") && output_has("stopping"));
	CHECK(r.repeats >= 3u && r.repeats <= 4u);
	return 0;
}

/* The second request of a run (drop with --force) is tried again too. */
static int test_busy_on_second_request(void)
{
	const fs_step_t steps[] = {ACCEPT(),
	                           EXPECT(DROP),
	                           SEND(RR_NET_FRAME_TOPIC_DROP_OK, dry_ok[1], drop_ok_len),
	                           EXPECT(DROP),
	                           SEND(RR_NET_FRAME_ERROR, busy[2], RR_NET_ERROR_BYTES),
	                           EXPECT(DROP),
	                           SEND(RR_NET_FRAME_TOPIC_DROP_OK, real_ok[3], drop_ok_len),
	                           END()};
	run_t r;

	CHECK(run_tool(RR_TOPIC_PATH, "drop-topic --force orders", steps,
	               sizeof(steps) / sizeof(steps[0]), &r) == 0);
	CHECK(r.code == 0 && output_has("dropped topic orders"));
	CHECK(output_has("aborted 2 prepared transactions"));
	return 0;
}

/* A transaction that came after the dry run: nothing is dropped, and the tool names the option. */
static int test_drop_txn_after_dry_run(void)
{
	static fs_capture_t sent;
	rr_net_topic_drop_t m;
	const fs_step_t steps[] = {ACCEPT(),
	                           EXPECT(DROP),
	                           SEND(RR_NET_FRAME_TOPIC_DROP_OK, dry_ok[1], drop_ok_len),
	                           {FS_EXPECT, DROP, NULL, 0, 0, &sent},
	                           SEND(RR_NET_FRAME_ERROR, confirm[2], RR_NET_ERROR_BYTES),
	                           END()};
	run_t r;

	CHECK(run_tool(RR_TOPIC_PATH, "drop-topic --force orders", steps,
	               sizeof(steps) / sizeof(steps[0]), &r) == 0);
	CHECK(rr_net_topic_drop_decode(sent.body, sent.len, &m) == RR_OK && m.flags == 0);
	CHECK(r.code == 1 && !output_has("dropped topic orders"));
	CHECK(output_has("a transaction used the topic after the check above: nothing was dropped"));
	CHECK(output_has("run again with --abort-transactions --force"));
	return 0;
}

/*
 * A try gets only the time left of -t: BUSY comes after 1.5 s of -t 2, and the retry's answer is
 * late. The tool gives up at about 2 s, not one full -t after the retry started.
 */
static int test_retry_gets_time_left(void)
{
	const fs_step_t steps[] = {ACCEPT(),     EXPECT(DROP),
	                           SLEEP(1500),  SEND(RR_NET_FRAME_ERROR, busy[1], RR_NET_ERROR_BYTES),
	                           EXPECT(DROP), SLEEP(3000),
	                           CLOSE()};
	run_t r;

	CHECK(run_tool(RR_TOPIC_PATH, "drop-topic --timeout=2 orders", steps,
	               sizeof(steps) / sizeof(steps[0]), &r) == 0);
	CHECK(r.code == 3);
	CHECK(r.elapsed_ms >= 1900u && r.elapsed_ms < 2900u);
	return 0;
}

/* A refusal is not tried again: one request, exit 1. */
static int test_denied_not_retried(void)
{
	const fs_step_t steps[] = {ACCEPT(), EXPECT(DROP),
	                           SEND(RR_NET_FRAME_ERROR, denied[1], RR_NET_ERROR_BYTES), END()};
	run_t r;

	CHECK(run_tool(RR_TOPIC_PATH, "drop-topic orders", steps, sizeof(steps) / sizeof(steps[0]),
	               &r) == 0);
	CHECK(r.code == 1);
	return 0;
}

/*
 * A lost connection after the request was sent: the outcome is unknown, so no retry. A retry
 * would connect again and wait for a hello that never comes, up to -t.
 */
static int test_lost_connection_not_retried(void)
{
	const fs_step_t steps[] = {ACCEPT(), EXPECT(DROP), CLOSE()};
	run_t r;

	CHECK(run_tool(RR_TOPIC_PATH, "drop-topic --timeout=3 orders", steps,
	               sizeof(steps) / sizeof(steps[0]), &r) == 0);
	CHECK(r.code == 3);
	CHECK(r.elapsed_ms < 1500u);
	return 0;
}

/* rr_health is a probe: BUSY is not tried again and keeps exit 1. */
static int test_health_not_retried(void)
{
	static uint8_t health_busy[RR_NET_ERROR_BYTES];
	rr_net_error_t e = {1, RR_NET_ERR_BUSY};

	rr_net_error_encode(&e, health_busy);

	const fs_step_t steps[] = {ACCEPT(), EXPECT(RR_NET_FRAME_HEALTH),
	                           SEND(RR_NET_FRAME_ERROR, health_busy, sizeof(health_busy)), END()};
	run_t r;

	CHECK(run_tool(RR_HEALTH_PATH, "", steps, sizeof(steps) / sizeof(steps[0]), &r) == 0);
	CHECK(r.code == 1 && !output_has("until the -t limit"));
	return 0;
}

/* rr_health does not wait for a stopping node either. */
static int test_health_stopping_hello(void)
{
	const fs_step_t steps[] = {REFUSE(hello_stopping)};
	run_t r;

	CHECK(run_tool(RR_HEALTH_PATH, "", steps, sizeof(steps) / sizeof(steps[0]), &r) == 0);
	CHECK(r.code == 1);
	return 0;
}

static int setup(void)
{
	rr_net_topic_drop_ok_t ok = {.flags = RR_NET_DROP_DRY_RUN};
	rr_net_error_t e = {0, RR_NET_ERR_STOPPING};
	rrt_ca_t ca;
	int rc = 1;

	rr_net_error_encode(&e, hello_stopping);

	rr_net_server_hello_t sh = {.version = RR_NET_CLIENT_VERSION,
	                            .max_in_flight = 16,
	                            .flags = RR_NET_SERVER_HELLO_DEPRECATED,
	                            .last_version = 0x0002};
	rr_net_version_refused_t vr = {0x0003, 0x0005};

	rr_net_server_hello_encode(&sh, hello_deprecated);
	rr_net_version_refused_encode(&vr, version_refused);

	for (uint32_t id = 1; id <= IDS_MAX; id++) {
		rr_net_error_t b = {id, RR_NET_ERR_BUSY};
		rr_net_error_t l = {id, RR_NET_ERR_NO_LEADER};
		rr_net_error_t s = {id, RR_NET_ERR_STOPPING};
		rr_net_error_t d = {id, RR_NET_ERR_DENIED};
		rr_net_error_t n = {id, RR_NET_ERR_CONFIRM_REQUIRED};

		rr_net_error_encode(&b, busy[id]);
		rr_net_error_encode(&l, no_leader[id]);
		rr_net_error_encode(&s, stopping[id]);
		rr_net_error_encode(&d, denied[id]);
		rr_net_error_encode(&n, confirm[id]);
		ok.request_id = id;
		ok.flags = RR_NET_DROP_DRY_RUN;
		rr_net_topic_drop_ok_encode(&ok, dry_ok[id], &drop_ok_len);
		ok.flags = 0;
		ok.index = 7;
		ok.prepared_txns = 2;
		rr_net_topic_drop_ok_encode(&ok, real_ok[id], &drop_ok_len);
		ok.index = 0;
		ok.prepared_txns = 0;
	}

	if (rr_dir_create_all(ROOT) == RR_OK && rrt_ca_create(&ca, "rr cli retry test ca") == 0) {
		rc = rrt_ca_write(&ca, ROOT "/ca.crt");
		rc |= rrt_issue(&ca, TC_USER, ROOT "/user.crt", ROOT "/user.key");
		rc |= rrt_issue(&ca, TC_NODE_PREFIX "fake", ROOT "/server.crt", ROOT "/server.key");
		rrt_ca_free(&ca);
	}

	return rc;
}

/* No common version: the node's range and which side to upgrade, exit 1, no retry. */
static int test_version_refused(void)
{
	const fs_step_t steps[] = {ANSWER(RR_NET_FRAME_VERSION_REFUSED, version_refused)};
	run_t r;

	CHECK(run_tool(RR_TOPIC_PATH, "drop-topic orders", steps, sizeof(steps) / sizeof(steps[0]),
	               &r) == 0);
	CHECK(r.code == 1);
	CHECK(output_has("rr_topic: the node speaks client protocol versions 0.3 to 0.5, this client "
	                 "0.1 to 0.1: upgrade the client\n"));
	return 0;
}

/* A deprecated version: the command runs, one line follows it, and the exit code stays. */
static int test_deprecated(void)
{
	const fs_step_t steps[] = {ANSWER(RR_NET_FRAME_SERVER_HELLO, hello_deprecated), EXPECT(DROP),
	                           SEND(RR_NET_FRAME_TOPIC_DROP_OK, dry_ok[1], drop_ok_len), END()};
	run_t r;

	CHECK(run_tool(RR_TOPIC_PATH, "drop-topic orders", steps, sizeof(steps) / sizeof(steps[0]),
	               &r) == 0);
	CHECK(r.code == 5);
	CHECK(output_ends_with("\nrr_topic: this client's protocol (0.1) is deprecated: nodes after "
	                       "0.2 refuse it; upgrade the client\n"));
	return 0;
}

typedef struct test_case {
	const char *name;
	int (*fn)(void);
} test_case_t;

static const test_case_t cases[] = {
    {"busy_then_ok", test_busy_then_ok},
    {"busy_until_limit", test_busy_until_limit},
    {"no_leader_then_ok", test_no_leader_then_ok},
    {"stopping_reconnects", test_stopping_reconnects},
    {"stopping_hello", test_stopping_hello},
    {"stopping_hello_until_limit", test_stopping_hello_until_limit},
    {"busy_on_second_request", test_busy_on_second_request},
    {"drop_txn_after_dry_run", test_drop_txn_after_dry_run},
    {"retry_gets_time_left", test_retry_gets_time_left},
    {"denied_not_retried", test_denied_not_retried},
    {"lost_connection_not_retried", test_lost_connection_not_retried},
    {"health_not_retried", test_health_not_retried},
    {"health_stopping_hello", test_health_stopping_hello},
    {"version_refused", test_version_refused},
    {"deprecated", test_deprecated},
};

/* With no argument every case runs; with names, only those. */
int main(int argc, char **argv)
{
	int failed = 0;

	rr_log_set_level(RR_LOG_ERROR);
	CHECK(setup() == 0);

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		int wanted = argc < 2;

		for (int a = 1; a < argc; a++) {
			wanted = wanted || strcmp(argv[a], cases[i].name) == 0;
		}

		if (wanted && show_output_on_fail(cases[i].fn()) != 0) {
			fprintf(stderr, "cli_retry: %s FAILED\n", cases[i].name);
			failed = 1;
		}
	}

	if (failed == 0) {
		puts("cli_retry: ok");
	}

	return failed;
}
