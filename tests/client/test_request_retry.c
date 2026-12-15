/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "fakeserver.h"
#include "ratchet/client/rr_client.h"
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

#define FAKE "testdata/request_retry"
#define ACCEPT() {FS_ACCEPT, 0, NULL, 0, 0, NULL}
#define EXPECT() {FS_EXPECT, RR_NET_FRAME_TOPIC_DROP, NULL, 0, 0, NULL}
#define SEND(type, data, len) {FS_SEND, (type), (data), (len), 0, NULL}
#define END() {FS_END, 0, NULL, 0, 0, NULL}
#define SLEEP(ms) {FS_SLEEP, 0, NULL, 0, (ms), NULL}
#define STEPS_MAX 16u

/* The first request of a connection has id 1, and every retry sends it again. */
static uint8_t no_leader[RR_NET_ERROR_BYTES];
static uint8_t drop_ok[RR_NET_TOPIC_DROP_OK_FIXED + RR_NET_TOPIC_NAME_BYTES];
static size_t drop_ok_len;
static uint8_t drop_ok_2[RR_NET_TOPIC_DROP_OK_FIXED + RR_NET_TOPIC_NAME_BYTES];
static size_t drop_ok_2_len;
static uint8_t redirect[RR_NET_REDIRECT_FIXED + RR_NET_HOST_MAX];
static size_t redirect_len;

typedef struct run {
	rrc_status_t st;
	int server_error;
	uint64_t elapsed_us;
} run_t;

/* One TOPIC_DROP dry run against the script, with max_redirects retries. */
static int run_drop(fs_t *fs, const fs_step_t *steps, size_t count, uint32_t max_redirects,
                    run_t *out)
{
	rrc_options_t o = {0};
	rrc_conn_t *c = NULL;
	rrc_topic_drop_info_t info;
	uint64_t t0 = 0;
	uint64_t t1 = 0;

	CHECK(fs_start(fs, FAKE "/server.crt", FAKE "/server.key", FAKE "/ca.crt", steps, count) == 0);
	o.host = "127.0.0.1";
	o.port = fs->port;
	o.cert_file = FAKE "/user.crt";
	o.key_file = FAKE "/user.key";
	o.ca_file = FAKE "/ca.crt";
	o.timeout_ms = 5000;
	o.max_redirects = max_redirects;
	CHECK(rrc_connect(&o, &c) == RRC_OK);
	CHECK(rr_clock_monotonic_us(&t0) == RR_OK);
	out->st = rrc_topic_drop(c, "orders", 1, &info);
	CHECK(rr_clock_monotonic_us(&t1) == RR_OK);
	out->server_error = rrc_last_server_error(c);
	out->elapsed_us = t1 - t0;
	rrc_close(c);
	CHECK(fs_join(fs) == 0);
	return 0;
}

/* Listen, and point the redirect at this server. */
static int listen_here(fs_t *fs)
{
	rr_net_redirect_t to = {1, 3, 0, "127.0.0.1"};

	memset(fs, 0, sizeof(*fs));
	CHECK(fs_listen(fs) == 0);
	to.port = fs->port;
	CHECK(rr_net_redirect_encode(&to, redirect, &redirect_len) == RR_OK);
	return 0;
}

/* NO_LEADER on every try: max_redirects + 1 requests, then the code, with no wait after the last.
 */
static int test_no_leader_every_time(void)
{
	fs_step_t steps[STEPS_MAX] = {ACCEPT()};
	size_t n = 1;
	fs_t fs;
	run_t r;

	for (uint32_t i = 0; i < 4u; i++) {
		steps[n++] = (fs_step_t) EXPECT();
		steps[n++] = (fs_step_t) SEND(RR_NET_FRAME_ERROR, no_leader, sizeof(no_leader));
	}

	steps[n++] = (fs_step_t) END();
	CHECK(listen_here(&fs) == 0);
	CHECK(run_drop(&fs, steps, n, 3, &r) == 0);
	CHECK(r.st == RRC_ERR_SERVER && r.server_error == RRC_SRV_NO_LEADER);
	/* Waits of 100, 200 and 300 ms; a wait after the last try would add 400 ms. */
	CHECK(r.elapsed_us >= 600000u && r.elapsed_us < 900000u);
	return 0;
}

/* A node that keeps redirecting: the redirect result, with no server code. */
static int test_redirect_loop(void)
{
	fs_t fs;
	run_t r;

	CHECK(listen_here(&fs) == 0);

	const fs_step_t steps[] = {
	    ACCEPT(), EXPECT(), SEND(RR_NET_FRAME_REDIRECT, redirect, redirect_len),
	    ACCEPT(), EXPECT(), SEND(RR_NET_FRAME_REDIRECT, redirect, redirect_len),
	    ACCEPT(), END()};

	CHECK(run_drop(&fs, steps, sizeof(steps) / sizeof(steps[0]), 1, &r) == 0);
	CHECK(r.st == RRC_ERR_REDIRECTS && r.server_error == RRC_SRV_NONE);
	return 0;
}

/* The last answer decides: NO_LEADER then a redirect is a redirect result. */
static int test_no_leader_then_redirect(void)
{
	fs_t fs;
	run_t r;

	CHECK(listen_here(&fs) == 0);

	const fs_step_t steps[] = {ACCEPT(),
	                           EXPECT(),
	                           SEND(RR_NET_FRAME_ERROR, no_leader, sizeof(no_leader)),
	                           EXPECT(),
	                           SEND(RR_NET_FRAME_REDIRECT, redirect, redirect_len),
	                           ACCEPT(),
	                           END()};

	CHECK(run_drop(&fs, steps, sizeof(steps) / sizeof(steps[0]), 1, &r) == 0);
	CHECK(r.st == RRC_ERR_REDIRECTS && r.server_error == RRC_SRV_NONE);
	return 0;
}

/* A redirect then NO_LEADER on the new node is NO_LEADER. */
static int test_redirect_then_no_leader(void)
{
	fs_t fs;
	run_t r;

	CHECK(listen_here(&fs) == 0);

	const fs_step_t steps[] = {
	    ACCEPT(), EXPECT(), SEND(RR_NET_FRAME_REDIRECT, redirect, redirect_len),
	    ACCEPT(), EXPECT(), SEND(RR_NET_FRAME_ERROR, no_leader, sizeof(no_leader)),
	    END()};

	CHECK(run_drop(&fs, steps, sizeof(steps) / sizeof(steps[0]), 1, &r) == 0);
	CHECK(r.st == RRC_ERR_SERVER && r.server_error == RRC_SRV_NO_LEADER);
	return 0;
}

/* NO_LEADER then an answer: success, and no code is left behind. */
static int test_no_leader_then_ok(void)
{
	fs_t fs;
	run_t r;

	CHECK(listen_here(&fs) == 0);

	const fs_step_t steps[] = {ACCEPT(),
	                           EXPECT(),
	                           SEND(RR_NET_FRAME_ERROR, no_leader, sizeof(no_leader)),
	                           EXPECT(),
	                           SEND(RR_NET_FRAME_TOPIC_DROP_OK, drop_ok, drop_ok_len),
	                           END()};

	CHECK(run_drop(&fs, steps, sizeof(steps) / sizeof(steps[0]), 1, &r) == 0);
	CHECK(r.st == RRC_OK && r.server_error == RRC_SRV_NONE);
	return 0;
}

/*
 * A request that times out closes the link: its late reply can never pass for the reply of the
 * next request, which opens the link again to the same node.
 */
static int test_timeout_reopens(void)
{
	fs_t fs;
	rrc_options_t o = {0};
	rrc_conn_t *c = NULL;
	rrc_topic_drop_info_t info;

	CHECK(listen_here(&fs) == 0);

	const fs_step_t steps[] = {
	    ACCEPT(), EXPECT(), SLEEP(1200),
	    ACCEPT(), EXPECT(), SEND(RR_NET_FRAME_TOPIC_DROP_OK, drop_ok_2, drop_ok_2_len),
	    END()};

	CHECK(fs_start(&fs, FAKE "/server.crt", FAKE "/server.key", FAKE "/ca.crt", steps,
	               sizeof(steps) / sizeof(steps[0])) == 0);
	o.host = "127.0.0.1";
	o.port = fs.port;
	o.cert_file = FAKE "/user.crt";
	o.key_file = FAKE "/user.key";
	o.ca_file = FAKE "/ca.crt";
	o.timeout_ms = 1000;
	CHECK(rrc_connect(&o, &c) == RRC_OK);
	CHECK(rrc_topic_drop(c, "orders", 1, &info) == RRC_ERR_TIMEOUT);
	CHECK(rrc_topic_drop(c, "orders", 1, &info) == RRC_OK);
	rrc_close(c);
	CHECK(fs_join(&fs) == 0);
	return 0;
}

static int setup(void)
{
	rr_net_error_t e = {1, RR_NET_ERR_NO_LEADER};
	rr_net_topic_drop_ok_t ok = {.request_id = 1, .flags = RR_NET_DROP_DRY_RUN};
	rrt_ca_t ca;
	int rc = 1;

	rr_net_error_encode(&e, no_leader);
	rr_net_topic_drop_ok_encode(&ok, drop_ok, &drop_ok_len);
	ok.request_id = 2;
	rr_net_topic_drop_ok_encode(&ok, drop_ok_2, &drop_ok_2_len);

	if (rr_dir_create_all(FAKE) == RR_OK && rrt_ca_create(&ca, "rr request retry test ca") == 0) {
		rc = rrt_ca_write(&ca, FAKE "/ca.crt");
		rc |= rrt_issue(&ca, TC_USER, FAKE "/user.crt", FAKE "/user.key");
		rc |= rrt_issue(&ca, TC_NODE_PREFIX "fake", FAKE "/server.crt", FAKE "/server.key");
		rrt_ca_free(&ca);
	}

	return rc;
}

int main(void)
{
	rr_log_set_level(RR_LOG_ERROR);
	CHECK(setup() == 0);
	CHECK(test_no_leader_every_time() == 0);
	CHECK(test_redirect_loop() == 0);
	CHECK(test_no_leader_then_redirect() == 0);
	CHECK(test_redirect_then_no_leader() == 0);
	CHECK(test_no_leader_then_ok() == 0);
	CHECK(test_timeout_reopens() == 0);
	puts("request_retry: ok");
	return 0;
}
