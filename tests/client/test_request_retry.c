/* SPDX-License-Identifier: AGPL-3.0-only */

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "fakeserver.h"
#include "ratchet/client/rr_client.h"
#include "ratchet/core/log.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/protocol.h"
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

/* The first request of a connection has id 1. */
static uint8_t no_leader[RR_NET_ERROR_BYTES];
static uint8_t busy[RR_NET_ERROR_BYTES];
static uint8_t stopping[RR_NET_ERROR_BYTES];
static uint8_t drop_ok_2[RR_NET_TOPIC_DROP_OK_FIXED + RR_NET_TOPIC_NAME_BYTES];
static size_t drop_ok_2_len;
static uint8_t redirect[RR_NET_REDIRECT_FIXED + RR_NET_HOST_MAX];
static size_t redirect_len;
static uint8_t redirect_other_id[RR_NET_REDIRECT_FIXED + RR_NET_HOST_MAX];
static size_t redirect_other_id_len;

typedef struct run {
	rrc_status_t st;
	int server_error;
	rrc_status_t next_st; /* a second drop on the same connection, when asked for */
	uint32_t group;       /* the last REDIRECT after the first drop */
	uint64_t term;
	int leads;
	uint16_t target_port; /* 0 with no target */
} run_t;

/* TOPIC_DROP dry runs against the script, with max_redirects redirects: one, or two with next. */
static int run_drop(fs_t *fs, const fs_step_t *steps, size_t count, uint32_t max_redirects,
                    bool next, run_t *out)
{
	rrc_options_t *o = NULL;
	rrc_conn_t *c = NULL;
	const rrc_topic_drop_info_t *info = NULL;

	CHECK(fs_start(fs, FAKE "/server.crt", FAKE "/server.key", FAKE "/ca.crt", steps, count) == 0);
	CHECK(rrc_options_new(&o) == RRC_OK);
	CHECK(rrc_options_set_node(o, "127.0.0.1", fs->port) == RRC_OK);
	CHECK(rrc_options_set_tls(o, FAKE "/user.crt", FAKE "/user.key", FAKE "/ca.crt") == RRC_OK);
	CHECK(rrc_options_set_timeout_ms(o, 5000) == RRC_OK);
	CHECK(rrc_options_set_max_redirects(o, max_redirects) == RRC_OK);
	CHECK(rrc_connect(o, &c) == RRC_OK);
	rrc_options_free(o);
	out->st = rrc_topic_drop(c, "orders", 1, &info);
	out->server_error = rrc_last_server_error(c);
	out->group = rrc_redirect_group(c);
	out->term = rrc_redirect_term(c);
	out->leads = rrc_redirect_leads(c);

	const char *host = NULL;

	out->target_port = 0;

	if (rrc_redirect_target(c, &host, &out->target_port) != RRC_OK) {
		out->target_port = 0;
	}

	out->next_st = next ? rrc_topic_drop(c, "orders", 1, &info) : RRC_OK;
	rrc_close(c);
	CHECK(fs_join(fs) == 0);
	return 0;
}

/* Listen, and point the redirect at this server. */
static int listen_here(fs_t *fs)
{
	rr_net_redirect_t to = {.request_id = 1,
	                        .term = 3,
	                        .host = "127.0.0.1",
	                        .group_id = 7,
	                        .role = RR_NET_REDIRECT_LEADER};

	memset(fs, 0, sizeof(*fs));
	CHECK(fs_listen(fs) == 0);
	to.port = fs->port;
	CHECK(rr_net_redirect_encode(&to, redirect, &redirect_len) == RR_OK);
	to.request_id = 9;
	CHECK(rr_net_redirect_encode(&to, redirect_other_id, &redirect_other_id_len) == RR_OK);
	return 0;
}

/*
 * Each refusal that means "not taken" comes back after one request, even with redirects left: the
 * script ends after it, so a second try would find the link closed.
 */
static int test_refusal_once(const uint8_t *error, int code)
{
	fs_t fs;
	run_t r;

	CHECK(listen_here(&fs) == 0);

	const fs_step_t steps[] = {ACCEPT(), EXPECT(),
	                           SEND(RR_NET_FRAME_ERROR, error, RR_NET_ERROR_BYTES), END()};

	CHECK(run_drop(&fs, steps, sizeof(steps) / sizeof(steps[0]), 5, false, &r) == 0);
	CHECK(r.st == RRC_ERR_SERVER && r.server_error == code);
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

	CHECK(run_drop(&fs, steps, sizeof(steps) / sizeof(steps[0]), 1, false, &r) == 0);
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

	CHECK(run_drop(&fs, steps, sizeof(steps) / sizeof(steps[0]), 1, false, &r) == 0);
	CHECK(r.st == RRC_ERR_SERVER && r.server_error == RRC_SRV_NO_LEADER);

	/* The redirect that was followed stays readable. */
	CHECK(r.group == 7 && r.term == 3 && r.leads == 1 && r.target_port == fs.port);
	return 0;
}

/* max_redirects 0: the redirect comes back and the link stays for the next request. */
static int test_no_follow(void)
{
	fs_t fs;
	run_t r;

	CHECK(listen_here(&fs) == 0);

	const fs_step_t steps[] = {ACCEPT(),
	                           EXPECT(),
	                           SEND(RR_NET_FRAME_REDIRECT, redirect, redirect_len),
	                           EXPECT(),
	                           SEND(RR_NET_FRAME_TOPIC_DROP_OK, drop_ok_2, drop_ok_2_len),
	                           END()};

	CHECK(run_drop(&fs, steps, sizeof(steps) / sizeof(steps[0]), 0, true, &r) == 0);
	CHECK(r.st == RRC_ERR_REDIRECT && r.server_error == RRC_SRV_NONE && r.next_st == RRC_OK);
	CHECK(r.group == 7 && r.term == 3 && r.leads == 1 && r.target_port == fs.port);
	return 0;
}

/* A REDIRECT for another request is a broken stream, never followed. */
static int test_redirect_other_id(void)
{
	fs_t fs;
	run_t r;

	CHECK(listen_here(&fs) == 0);

	const fs_step_t steps[] = {
	    ACCEPT(), EXPECT(), SEND(RR_NET_FRAME_REDIRECT, redirect_other_id, redirect_other_id_len),
	    END()};

	CHECK(run_drop(&fs, steps, sizeof(steps) / sizeof(steps[0]), 5, false, &r) == 0);
	CHECK(r.st == RRC_ERR_PROTOCOL && r.group == RRC_GROUP_NONE && r.target_port == 0);
	return 0;
}

/* NO_LEADER keeps the connection: the caller's next request, a new id, goes on it. */
static int test_no_leader_then_ok(void)
{
	fs_t fs;
	run_t r;

	CHECK(listen_here(&fs) == 0);

	const fs_step_t steps[] = {ACCEPT(),
	                           EXPECT(),
	                           SEND(RR_NET_FRAME_ERROR, no_leader, sizeof(no_leader)),
	                           EXPECT(),
	                           SEND(RR_NET_FRAME_TOPIC_DROP_OK, drop_ok_2, drop_ok_2_len),
	                           END()};

	CHECK(run_drop(&fs, steps, sizeof(steps) / sizeof(steps[0]), 1, true, &r) == 0);
	CHECK(r.st == RRC_ERR_SERVER && r.server_error == RRC_SRV_NO_LEADER && r.next_st == RRC_OK);
	CHECK(r.group == RRC_GROUP_NONE && r.term == 0 && r.leads == 0 && r.target_port == 0);
	CHECK(rrc_redirect_group(NULL) == RRC_GROUP_NONE && rrc_redirect_term(NULL) == 0 &&
	      rrc_redirect_leads(NULL) == 0);
	return 0;
}

/* Not taken: BUSY, STOPPING and NO_LEADER on RRC_ERR_SERVER, and nothing else. */
static int test_not_taken(void)
{
	CHECK(rrc_not_taken(RRC_ERR_SERVER, RRC_SRV_BUSY) &&
	      rrc_not_taken(RRC_ERR_SERVER, RRC_SRV_STOPPING) &&
	      rrc_not_taken(RRC_ERR_SERVER, RRC_SRV_NO_LEADER));
	CHECK(!rrc_not_taken(RRC_ERR_SERVER, RRC_SRV_NONE) &&
	      !rrc_not_taken(RRC_ERR_SERVER, RRC_SRV_DENIED) &&
	      !rrc_not_taken(RRC_ERR_SERVER, RRC_SRV_INTERNAL) &&
	      !rrc_not_taken(RRC_ERR_SERVER, RRC_SRV_NOT_CAUGHT_UP) &&
	      !rrc_not_taken(RRC_ERR_TIMEOUT, RRC_SRV_BUSY) &&
	      !rrc_not_taken(RRC_ERR_IO, RRC_SRV_NO_LEADER) &&
	      !rrc_not_taken(RRC_ERR_REDIRECTS, RRC_SRV_NONE) && !rrc_not_taken(RRC_OK, RRC_SRV_NONE));
	return 0;
}

/*
 * A request that times out closes the link: its late reply can never pass for the reply of the
 * next request, which opens the link again to the same node.
 */
static int test_timeout_reopens(void)
{
	fs_t fs;
	rrc_options_t *o = NULL;
	rrc_conn_t *c = NULL;
	const rrc_topic_drop_info_t *info = NULL;

	CHECK(listen_here(&fs) == 0);

	const fs_step_t steps[] = {
	    ACCEPT(), EXPECT(), SLEEP(1200),
	    ACCEPT(), EXPECT(), SEND(RR_NET_FRAME_TOPIC_DROP_OK, drop_ok_2, drop_ok_2_len),
	    END()};

	CHECK(fs_start(&fs, FAKE "/server.crt", FAKE "/server.key", FAKE "/ca.crt", steps,
	               sizeof(steps) / sizeof(steps[0])) == 0);
	CHECK(rrc_options_new(&o) == RRC_OK);
	CHECK(rrc_options_set_node(o, "127.0.0.1", fs.port) == RRC_OK);
	CHECK(rrc_options_set_tls(o, FAKE "/user.crt", FAKE "/user.key", FAKE "/ca.crt") == RRC_OK);
	CHECK(rrc_options_set_timeout_ms(o, 1000) == RRC_OK);
	CHECK(rrc_connect(o, &c) == RRC_OK);
	rrc_options_free(o);
	CHECK(rrc_topic_drop(c, "orders", 1, &info) == RRC_ERR_TIMEOUT);
	CHECK(rrc_topic_drop(c, "orders", 1, &info) == RRC_OK);
	rrc_close(c);
	CHECK(fs_join(&fs) == 0);
	return 0;
}

/* An SSL error the caller left queued does not turn a read timeout into RRC_ERR_IO. */
static int test_stale_error_read_timeout(void)
{
	fs_t fs;
	rrc_options_t *o = NULL;
	rrc_conn_t *c = NULL;
	const rrc_topic_drop_info_t *info = NULL;

	CHECK(listen_here(&fs) == 0);

	const fs_step_t steps[] = {ACCEPT(), EXPECT(), SLEEP(600)};

	CHECK(fs_start(&fs, FAKE "/server.crt", FAKE "/server.key", FAKE "/ca.crt", steps,
	               sizeof(steps) / sizeof(steps[0])) == 0);
	CHECK(rrc_options_new(&o) == RRC_OK);
	CHECK(rrc_options_set_node(o, "127.0.0.1", fs.port) == RRC_OK);
	CHECK(rrc_options_set_tls(o, FAKE "/user.crt", FAKE "/user.key", FAKE "/ca.crt") == RRC_OK);
	CHECK(rrc_options_set_timeout_ms(o, 300) == RRC_OK);
	CHECK(rrc_connect(o, &c) == RRC_OK);
	rrc_options_free(o);
	ERR_raise(ERR_LIB_SSL, SSL_R_BAD_LENGTH);

	rrc_status_t st = rrc_topic_drop(c, "orders", 1, &info);

	ERR_clear_error();
	rrc_close(c);
	CHECK(fs_join(&fs) == 0);
	CHECK(st == RRC_ERR_TIMEOUT);
	return 0;
}

static int setup(void)
{
	rr_net_error_t e = {1, RR_NET_ERR_NO_LEADER};
	rr_net_error_t b = {1, RR_NET_ERR_BUSY};
	rr_net_error_t st = {1, RR_NET_ERR_STOPPING};
	rr_net_topic_drop_ok_t ok = {.request_id = 2, .flags = RR_NET_DROP_DRY_RUN};
	rrt_ca_t ca;
	int rc = 1;

	rr_net_error_encode(&e, no_leader);
	rr_net_error_encode(&b, busy);
	rr_net_error_encode(&st, stopping);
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
	CHECK(test_not_taken() == 0);
	CHECK(test_refusal_once(no_leader, RRC_SRV_NO_LEADER) == 0);
	CHECK(test_refusal_once(busy, RRC_SRV_BUSY) == 0);
	CHECK(test_refusal_once(stopping, RRC_SRV_STOPPING) == 0);
	CHECK(test_redirect_loop() == 0);
	CHECK(test_redirect_then_no_leader() == 0);
	CHECK(test_no_follow() == 0);
	CHECK(test_redirect_other_id() == 0);
	CHECK(test_no_leader_then_ok() == 0);
	CHECK(test_timeout_reopens() == 0);
	CHECK(test_stale_error_read_timeout() == 0);
	puts("request_retry: ok");
	return 0;
}
