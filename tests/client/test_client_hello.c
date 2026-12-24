/* SPDX-License-Identifier: AGPL-3.0-only */

/*
 * The version negotiation of librr_client against a scripted server: each answer to its
 * CLIENT_HELLO, at connect and at a reopen of the link.
 */

#include <stdio.h>
#include <string.h>

#include "fakeserver.h"
#include "ratchet/client/rr_client.h"
#include "ratchet/core/endian.h"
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

#define FAKE "testdata/client_hello"
#define ACCEPT() {FS_ACCEPT, 0, NULL, 0, 0, NULL}
#define ANSWER(type, data, len) {FS_ANSWER, (type), (data), (len), 0, NULL}
#define EXPECT() {FS_EXPECT, RR_NET_FRAME_TOPIC_DROP, NULL, 0, 0, NULL}
#define SEND(type, data, len) {FS_SEND, (type), (data), (len), 0, NULL}
#define SLEEP(ms) {FS_SLEEP, 0, NULL, 0, (ms), NULL}
#define CLOSE() {FS_CLOSE, 0, NULL, 0, 0, NULL}
#define END() {FS_END, 0, NULL, 0, 0, NULL}

static uint8_t drop_ok_3[RR_NET_TOPIC_DROP_OK_FIXED + RR_NET_TOPIC_NAME_BYTES];
static size_t drop_ok_3_len;

typedef struct run {
	rrc_status_t st;
	rrc_versions_t node;
	int deprecated;
	uint16_t last_version;
} run_t;

static void server_hello(uint16_t version, uint16_t flags, uint16_t last,
                         uint8_t out[RR_NET_SERVER_HELLO_BYTES])
{
	rr_net_server_hello_t h = {.version = version,
	                           .max_message_bytes = 1u << 20,
	                           .max_frame_bytes = 1u << 20,
	                           .max_in_flight = 16,
	                           .flags = flags,
	                           .last_version = last};

	rr_net_server_hello_encode(&h, out);
}

static void refused(uint16_t min, uint16_t max, uint8_t out[RR_NET_VERSION_REFUSED_BYTES])
{
	rr_put_le16(out, min);
	rr_put_le16(out + 2, max);
}

static int options(const fs_t *fs, uint32_t timeout_ms, rrc_options_t **out)
{
	CHECK(rrc_options_new(out) == RRC_OK);
	CHECK(rrc_options_set_node(*out, "127.0.0.1", fs->port) == RRC_OK);
	CHECK(rrc_options_set_tls(*out, FAKE "/user.crt", FAKE "/user.key", FAKE "/ca.crt") == RRC_OK);
	CHECK(rrc_options_set_timeout_ms(*out, timeout_ms) == RRC_OK);
	return 0;
}

/* Connect once against a server that answers the hello with one frame. */
static int connect_once(uint8_t type, const uint8_t *body, size_t len, run_t *out)
{
	fs_t fs;
	rrc_options_t *o = NULL;
	rrc_conn_t *c = NULL;
	const fs_step_t steps[] = {ANSWER(type, body, len)};

	CHECK(fs_listen(&fs) == 0);
	CHECK(fs_start(&fs, FAKE "/server.crt", FAKE "/server.key", FAKE "/ca.crt", steps, 1) == 0);
	CHECK(options(&fs, 5000, &o) == 0);
	out->node = (rrc_versions_t) {0xFFFFu, 0xFFFFu};
	out->st = rrc_connect_ex(o, &c, NULL, &out->node);
	out->deprecated = c != NULL ? rrc_conn_deprecated(c, &out->last_version) : -1;
	rrc_options_free(o);
	rrc_close(c);
	CHECK(fs_join(&fs) == 0);
	return 0;
}

static int test_server_hello(void)
{
	uint8_t b[RR_NET_SERVER_HELLO_BYTES];
	run_t r;

	server_hello(RR_NET_CLIENT_VERSION, 0, 0, b);
	CHECK(connect_once(RR_NET_FRAME_SERVER_HELLO, b, sizeof(b), &r) == 0);
	CHECK(r.st == RRC_OK && r.node.min == 0 && r.node.max == 0);
	CHECK(r.deprecated == 0 && r.last_version == 0);

	server_hello(RR_NET_CLIENT_VERSION, RR_NET_SERVER_HELLO_DEPRECATED, 0x0002, b);
	CHECK(connect_once(RR_NET_FRAME_SERVER_HELLO, b, sizeof(b), &r) == 0);
	CHECK(r.st == RRC_OK && r.deprecated == 1 && r.last_version == 0x0002);

	/* A node below this library's lowest names only its highest. */
	server_hello(RR_NET_CLIENT_VERSION_MIN - 1u, 0, 0, b);
	CHECK(connect_once(RR_NET_FRAME_SERVER_HELLO, b, sizeof(b), &r) == 0);
	CHECK(r.st == RRC_ERR_VERSION && r.node.min == 0 &&
	      r.node.max == RR_NET_CLIENT_VERSION_MIN - 1u);

	/* Above what was sent breaks the rule. */
	server_hello(RR_NET_CLIENT_VERSION + 1u, 0, 0, b);
	CHECK(connect_once(RR_NET_FRAME_SERVER_HELLO, b, sizeof(b), &r) == 0);
	CHECK(r.st == RRC_ERR_PROTOCOL && r.node.min == 0 && r.node.max == 0);

	server_hello(RR_NET_CLIENT_VERSION, 0, 0, b);
	rr_put_le16(b + 2, 0x0002);
	CHECK(connect_once(RR_NET_FRAME_SERVER_HELLO, b, sizeof(b), &r) == 0);
	CHECK(r.st == RRC_ERR_PROTOCOL);
	return 0;
}

static int test_version_refused(void)
{
	uint8_t b[RR_NET_VERSION_REFUSED_BYTES];
	run_t r;

	refused(RR_NET_CLIENT_VERSION + 2u, RR_NET_CLIENT_VERSION + 4u, b);
	CHECK(connect_once(RR_NET_FRAME_VERSION_REFUSED, b, sizeof(b), &r) == 0);
	CHECK(r.st == RRC_ERR_VERSION && r.node.min == RR_NET_CLIENT_VERSION + 2u &&
	      r.node.max == RR_NET_CLIENT_VERSION + 4u);

	/* A range that holds what was sent is no refusal. */
	refused(RR_NET_CLIENT_VERSION, RR_NET_CLIENT_VERSION, b);
	CHECK(connect_once(RR_NET_FRAME_VERSION_REFUSED, b, sizeof(b), &r) == 0);
	CHECK(r.st == RRC_ERR_PROTOCOL && r.node.min == 0 && r.node.max == 0);

	refused(RR_NET_CLIENT_VERSION + 2u, RR_NET_CLIENT_VERSION + 4u, b);
	CHECK(connect_once(RR_NET_FRAME_VERSION_REFUSED, b, 3, &r) == 0);
	CHECK(r.st == RRC_ERR_PROTOCOL);
	return 0;
}

/*
 * A request that opens the link again meets each answer: a refusal is its status, with the
 * range, and the deprecation follows the link that is open.
 */
static int test_reopen(void)
{
	fs_t fs;
	rrc_options_t *o = NULL;
	rrc_conn_t *c = NULL;
	const rrc_topic_drop_info_t *info = NULL;
	uint8_t deprecated[RR_NET_SERVER_HELLO_BYTES];
	uint8_t refuse[RR_NET_VERSION_REFUSED_BYTES];
	rrc_versions_t v = {0, 0};
	uint16_t last = 0;

	server_hello(RR_NET_CLIENT_VERSION, RR_NET_SERVER_HELLO_DEPRECATED, 0x0002, deprecated);
	refused(RR_NET_CLIENT_VERSION + 2u, RR_NET_CLIENT_VERSION + 4u, refuse);

	const fs_step_t steps[] = {ANSWER(RR_NET_FRAME_SERVER_HELLO, deprecated, sizeof(deprecated)),
	                           EXPECT(),
	                           SLEEP(1200),
	                           ANSWER(RR_NET_FRAME_VERSION_REFUSED, refuse, sizeof(refuse)),
	                           CLOSE(),
	                           ACCEPT(),
	                           EXPECT(),
	                           SEND(RR_NET_FRAME_TOPIC_DROP_OK, drop_ok_3, drop_ok_3_len),
	                           END()};

	CHECK(fs_listen(&fs) == 0);
	CHECK(fs_start(&fs, FAKE "/server.crt", FAKE "/server.key", FAKE "/ca.crt", steps,
	               sizeof(steps) / sizeof(steps[0])) == 0);
	CHECK(options(&fs, 1000, &o) == 0);
	CHECK(rrc_connect(o, &c) == RRC_OK);
	rrc_options_free(o);
	CHECK(rrc_conn_deprecated(c, &last) == 1 && last == 0x0002);
	CHECK(rrc_topic_drop(c, "orders", 1, 0, &info) == RRC_ERR_TIMEOUT);
	CHECK(rrc_topic_drop(c, "orders", 1, 0, &info) == RRC_ERR_VERSION);
	rrc_last_node_versions(c, &v);
	CHECK(v.min == RR_NET_CLIENT_VERSION + 2u && v.max == RR_NET_CLIENT_VERSION + 4u);
	CHECK(rrc_conn_deprecated(c, NULL) == 0);
	CHECK(rrc_topic_drop(c, "orders", 1, 0, &info) == RRC_OK);
	rrc_last_node_versions(c, &v);
	CHECK(v.min == 0 && v.max == 0);
	CHECK(rrc_conn_deprecated(c, &last) == 0 && last == 0);
	CHECK(rrc_conn_deprecated(c, NULL) == 0);
	rrc_close(c);
	CHECK(fs_join(&fs) == 0);
	return 0;
}

/*
 * A node that stops accepting clients says so with request id 0 and closes: the caller sees that
 * code from the next request, as it does from a refused connect. The request after it dials the
 * node again and meets the answer to its hello.
 */
static int test_not_accepting(void)
{
	fs_t fs;
	rrc_options_t *o = NULL;
	rrc_conn_t *c = NULL;
	const rrc_topic_drop_info_t *info = NULL;
	uint8_t pushed[RR_NET_ERROR_BYTES];
	rr_net_error_t e = {0, RR_NET_ERR_NOT_ACCEPTING};
	run_t r;

	rr_net_error_encode(&e, pushed);
	CHECK(connect_once(RR_NET_FRAME_ERROR, pushed, sizeof(pushed), &r) == 0);
	CHECK(r.st == RRC_ERR_SERVER);

	const fs_step_t steps[] = {ACCEPT(), SEND(RR_NET_FRAME_ERROR, pushed, sizeof(pushed)), EXPECT(),
	                           CLOSE(), ANSWER(RR_NET_FRAME_ERROR, pushed, sizeof(pushed))};

	CHECK(fs_listen(&fs) == 0);
	CHECK(fs_start(&fs, FAKE "/server.crt", FAKE "/server.key", FAKE "/ca.crt", steps,
	               sizeof(steps) / sizeof(steps[0])) == 0);
	CHECK(options(&fs, 5000, &o) == 0);
	CHECK(rrc_connect(o, &c) == RRC_OK);
	rrc_options_free(o);

	rrc_status_t st = rrc_topic_drop(c, "orders", 1, 0, &info);
	int code = rrc_last_server_error(c);
	rrc_status_t next_st = rrc_topic_drop(c, "orders", 1, 0, &info);
	int next_code = rrc_last_server_error(c);

	rrc_close(c);
	fprintf(stderr, "request after the pushed error: %s, server error %d\n", rrc_strerror(st),
	        code);
	CHECK(st == RRC_ERR_SERVER);
	CHECK(code == RRC_SRV_NOT_ACCEPTING);

	/* Every step ran: the second request made a new connection. */
	CHECK(fs_join(&fs) == 0);
	CHECK(next_st == RRC_ERR_SERVER && next_code == RRC_SRV_NOT_ACCEPTING);
	return 0;
}

static int test_library_range(void)
{
	rrc_versions_t v = {0, 0};

	rrc_protocol_versions(&v);
	CHECK(v.min == RR_NET_CLIENT_VERSION_MIN && v.max == RR_NET_CLIENT_VERSION);
	rrc_protocol_versions(NULL);
	CHECK(strcmp(rrc_strerror(RRC_ERR_VERSION), "unknown status") != 0);
	CHECK(rrc_not_taken(RRC_ERR_VERSION, RRC_SRV_NONE) == 0);
	return 0;
}

static int setup(void)
{
	rr_net_topic_drop_ok_t ok = {.request_id = 3, .flags = RR_NET_DROP_DRY_RUN};
	rrt_ca_t ca;
	int rc = 1;

	rr_net_topic_drop_ok_encode(&ok, drop_ok_3, &drop_ok_3_len);

	if (rr_dir_create_all(FAKE) == RR_OK && rrt_ca_create(&ca, "rr client hello test ca") == 0) {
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
	CHECK(test_library_range() == 0);
	CHECK(test_server_hello() == 0);
	CHECK(test_version_refused() == 0);
	CHECK(test_reopen() == 0);
	CHECK(test_not_accepting() == 0);
	puts("client_hello: ok");
	return 0;
}
