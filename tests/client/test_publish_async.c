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

#define FAKE "testdata/publish_async"
#define ACCEPT() {FS_ACCEPT, 0, NULL, 0, 0, NULL}
#define EXPECT() {FS_EXPECT, RR_NET_FRAME_PUBLISH, NULL, 0, 0, NULL}
#define SEND(type, data, len) {FS_SEND, (type), (data), (len), 0, NULL}
#define SLEEP(ms) {FS_SLEEP, 0, NULL, 0, (ms), NULL}
#define CLOSE() {FS_CLOSE, 0, NULL, 0, 0, NULL}
#define END() {FS_END, 0, NULL, 0, 0, NULL}
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* The fake server's hello gives max in flight 16. */
#define WINDOW 16u

/* Answers by request id: the first request of a connection object has id 1. */
static uint8_t ok[WINDOW + 3u][RR_NET_PUBLISH_OK_FIXED + 1u];
static uint8_t conflict[RR_NET_PUBLISH_OK_FIXED + 1u];
static uint8_t conflict_first[RR_NET_PUBLISH_OK_FIXED + 1u];
static uint8_t denied[RR_NET_ERROR_BYTES];
static uint8_t rejected[RR_NET_EXT_REJECTED_FIXED + RR_NET_EXT_NAME_BYTES + RR_NET_EXT_TEXT_BYTES];
static size_t rejected_len;
static uint8_t rejected_max[sizeof(rejected)];
static size_t rejected_max_len;
static uint8_t redirect[RR_NET_REDIRECT_FIXED + RR_NET_HOST_MAX];
static size_t redirect_len;

static const uint8_t msg_id[RRC_ID_BYTES] = {1};

static int start(fs_t *fs, const fs_step_t *steps, size_t count, rrc_conn_t **c)
{
	rrc_options_t *o = NULL;

	CHECK(fs_start(fs, FAKE "/server.crt", FAKE "/server.key", FAKE "/ca.crt", steps, count) == 0);
	CHECK(rrc_options_new(&o) == RRC_OK);
	CHECK(rrc_options_set_node(o, "127.0.0.1", fs->port) == RRC_OK);
	CHECK(rrc_options_set_tls(o, FAKE "/user.crt", FAKE "/user.key", FAKE "/ca.crt") == RRC_OK);
	CHECK(rrc_options_set_timeout_ms(o, 2000) == RRC_OK);
	CHECK(rrc_connect(o, c) == RRC_OK);
	rrc_options_free(o);
	return 0;
}

static rrc_status_t send_tag(rrc_conn_t *c, uint64_t tag)
{
	return rrc_publish_send(c, "orders", msg_id, NULL, 0, "v", 1, NULL, 0, tag);
}

/* Poll until want answers are copied into out, or about 5 s pass. */
static int poll_all(rrc_conn_t *c, rrc_publish_done_t *out, size_t want)
{
	size_t got = 0;

	for (size_t round = 0; round < 50u + want && got < want; round++) {
		const rrc_publish_done_t *d = NULL;

		CHECK(rrc_publish_poll(c, 100, &d) == RRC_OK);

		if (d != NULL) {
			out[got++] = *d;
		}
	}

	CHECK(got == want);
	return 0;
}

/* Poll up to 2 s for one answer. */
static const rrc_publish_done_t *poll_one(rrc_conn_t *c)
{
	const rrc_publish_done_t *d = NULL;

	return rrc_publish_poll(c, 2000, &d) == RRC_OK ? d : NULL;
}

/*
 * An answer stays as it was until the next poll: a send and a refused request leave it. The next
 * answer replaces it whole, and a poll with nothing unanswered gives NULL.
 */
static int test_poll_pointer(void)
{
	static const rrc_publish_done_t other = {99, RRC_ERR_IO, 0, 0, 0};
	fs_t fs = {0};
	rrc_conn_t *c = NULL;
	const rrc_publish_done_t *d = &other;
	int result = -1;

	CHECK(fs_listen(&fs) == 0);

	const fs_step_t steps[] = {
	    ACCEPT(),
	    EXPECT(),
	    EXPECT(),
	    SEND(RR_NET_FRAME_PUBLISH_OK, conflict_first, sizeof(conflict_first)),
	    SEND(RR_NET_FRAME_ERROR, denied, sizeof(denied)),
	    EXPECT(),
	    SEND(RR_NET_FRAME_PUBLISH_OK, ok[3], sizeof(ok[3])),
	    END()};

	CHECK(start(&fs, steps, COUNT(steps), &c) == 0);
	CHECK(rrc_publish_poll(c, 0, &d) == RRC_OK && d == NULL);
	CHECK(send_tag(c, 1) == RRC_OK && send_tag(c, 2) == RRC_OK);

	const rrc_publish_done_t *first = poll_one(c);

	CHECK(first != NULL && first->tag == 1 && first->status == RRC_OK);
	CHECK(first->result == RRC_PUBLISH_CONFLICT);
	CHECK(send_tag(c, 3) == RRC_OK);
	CHECK(rrc_publish(c, "orders", msg_id, NULL, 0, "v", 1, NULL, 0, &result) == RRC_ERR_PENDING);
	CHECK(first->tag == 1 && first->status == RRC_OK && first->result == RRC_PUBLISH_CONFLICT);

	const rrc_publish_done_t *second = poll_one(c);

	CHECK(second != NULL && second->tag == 2 && second->status == RRC_ERR_SERVER);
	CHECK(second->server_error == RRC_SRV_DENIED);

	const rrc_publish_done_t *third = poll_one(c);

	CHECK(third != NULL && third->tag == 3 && third->status == RRC_OK);
	CHECK(third->result == RRC_PUBLISH_OK && third->server_error == 0 && third->reject_code == 0);
	d = &other;
	CHECK(rrc_publish_poll(c, 0, &d) == RRC_OK && d == NULL);
	rrc_close(c);
	CHECK(fs_join(&fs) == 0);
	return 0;
}

/* Every kind of answer, in send order, each with its own tag; the link stays open after them. */
static int test_answers_in_order(void)
{
	fs_t fs = {0};
	rrc_conn_t *c = NULL;
	rrc_publish_done_t d[5];
	const char *host = NULL;
	uint16_t port = 0;
	int result = -1;

	CHECK(fs_listen(&fs) == 0);

	const fs_step_t steps[] = {ACCEPT(),
	                           EXPECT(),
	                           EXPECT(),
	                           EXPECT(),
	                           EXPECT(),
	                           EXPECT(),
	                           SEND(RR_NET_FRAME_PUBLISH_OK, ok[1], sizeof(ok[1])),
	                           SEND(RR_NET_FRAME_ERROR, denied, sizeof(denied)),
	                           SEND(RR_NET_FRAME_EXT_REJECTED, rejected, rejected_len),
	                           SEND(RR_NET_FRAME_REDIRECT, redirect, redirect_len),
	                           SEND(RR_NET_FRAME_PUBLISH_OK, conflict, sizeof(conflict)),
	                           EXPECT(),
	                           SEND(RR_NET_FRAME_PUBLISH_OK, ok[6], sizeof(ok[6])),
	                           END()};

	CHECK(start(&fs, steps, COUNT(steps), &c) == 0);
	CHECK(rrc_redirect_target(c, &host, &port) == RRC_ERR_ARG);
	CHECK(rrc_redirect_group(c) == RRC_GROUP_NONE && rrc_redirect_leads(c) == 0);

	for (uint64_t t = 0; t < 5; t++) {
		CHECK(send_tag(c, 100 + t) == RRC_OK);
	}

	CHECK(rrc_publish_pending(c) == 5);
	CHECK(poll_all(c, d, 5) == 0);
	CHECK(rrc_publish_pending(c) == 0);

	for (uint64_t t = 0; t < 5; t++) {
		CHECK(d[t].tag == 100 + t);
	}

	CHECK(d[0].status == RRC_OK && d[0].result == RRC_PUBLISH_OK);
	CHECK(d[1].status == RRC_ERR_SERVER && d[1].server_error == RRC_SRV_DENIED);
	CHECK(d[2].status == RRC_ERR_REJECTED && d[2].reject_code == 7);
	CHECK(rrc_last_rejection(c)->code == 7 && strcmp(rrc_last_rejection(c)->ext, "audit") == 0 &&
	      strcmp(rrc_last_rejection(c)->text, "no owner") == 0);
	CHECK(d[3].status == RRC_ERR_REDIRECT);
	CHECK(rrc_redirect_target(c, &host, &port) == RRC_OK && strcmp(host, "10.0.0.2") == 0 &&
	      port == 7001);
	CHECK(rrc_redirect_group(c) == 9 && rrc_redirect_term(c) == 3 && rrc_redirect_leads(c) == 1);
	CHECK(d[4].status == RRC_OK && d[4].result == RRC_PUBLISH_CONFLICT);

	/* Nothing is unanswered, so a blocking request goes on the same link. */
	CHECK(rrc_publish(c, "orders", msg_id, NULL, 0, "v", 1, NULL, 0, &result) == RRC_OK &&
	      result == RRC_PUBLISH_OK);
	rrc_close(c);
	CHECK(fs_join(&fs) == 0);
	return 0;
}

/* A full window refuses the next send, and unanswered publishes refuse every other request. */
static int test_full_and_pending(void)
{
	fs_t fs = {0};
	rrc_conn_t *c = NULL;
	rrc_publish_done_t d[WINDOW + 1u];
	fs_step_t steps[2u + 3u * WINDOW + 2u];
	size_t n = 0;

	CHECK(fs_listen(&fs) == 0);
	steps[n++] = (fs_step_t) ACCEPT();

	for (size_t i = 0; i < WINDOW; i++) {
		steps[n++] = (fs_step_t) EXPECT();
	}

	steps[n++] = (fs_step_t) SLEEP(300);

	for (size_t i = 0; i < WINDOW; i++) {
		steps[n++] = (fs_step_t) SEND(RR_NET_FRAME_PUBLISH_OK, ok[i + 1u], sizeof(ok[i + 1u]));
	}

	steps[n++] = (fs_step_t) EXPECT();
	steps[n++] = (fs_step_t) SEND(RR_NET_FRAME_PUBLISH_OK, ok[WINDOW + 2u], sizeof(ok[0]));
	steps[n++] = (fs_step_t) END();
	CHECK(start(&fs, steps, n, &c) == 0);
	CHECK(rrc_server_info(c)->max_in_flight == WINDOW);

	for (uint64_t t = 0; t < WINDOW; t++) {
		CHECK(send_tag(c, t) == RRC_OK);
	}

	CHECK(send_tag(c, 99) == RRC_ERR_FULL && rrc_publish_pending(c) == WINDOW);
	CHECK(rrc_publish(c, "orders", msg_id, NULL, 0, "v", 1, NULL, 0, NULL) == RRC_ERR_PENDING);
	CHECK(poll_all(c, d, WINDOW) == 0);

	for (uint64_t t = 0; t < WINDOW; t++) {
		CHECK(d[t].tag == t && d[t].status == RRC_OK);
	}

	/* The full send used no request id, the refused rrc_publish used WINDOW + 1. */
	CHECK(send_tag(c, 200) == RRC_OK);
	CHECK(poll_all(c, d, 1) == 0 && d[0].tag == 200 && d[0].status == RRC_OK);
	rrc_close(c);
	CHECK(fs_join(&fs) == 0);
	return 0;
}

/* A lost link answers each unanswered publish with RRC_ERR_IO; the next send opens it again. */
static int test_lost_link(void)
{
	fs_t fs = {0};
	rrc_conn_t *c = NULL;
	rrc_publish_done_t d[3];

	CHECK(fs_listen(&fs) == 0);

	const fs_step_t steps[] = {ACCEPT(),
	                           EXPECT(),
	                           EXPECT(),
	                           EXPECT(),
	                           SEND(RR_NET_FRAME_PUBLISH_OK, ok[1], sizeof(ok[1])),
	                           CLOSE(),
	                           ACCEPT(),
	                           EXPECT(),
	                           SEND(RR_NET_FRAME_PUBLISH_OK, ok[4], sizeof(ok[4])),
	                           END()};

	CHECK(start(&fs, steps, COUNT(steps), &c) == 0);

	for (uint64_t t = 0; t < 3; t++) {
		CHECK(send_tag(c, t) == RRC_OK);
	}

	CHECK(poll_all(c, d, 2) == 0);
	CHECK(d[0].status == RRC_OK && d[1].status == RRC_ERR_IO && d[1].tag == 1);

	/* An answer is still to give, so the closed link is not opened again. */
	CHECK(send_tag(c, 9) == RRC_ERR_IO && rrc_publish_pending(c) == 1);
	CHECK(poll_all(c, d, 1) == 0 && d[0].status == RRC_ERR_IO && d[0].tag == 2);
	CHECK(rrc_publish_pending(c) == 0);
	CHECK(send_tag(c, 3) == RRC_OK);
	CHECK(poll_all(c, d, 1) == 0 && d[0].tag == 3 && d[0].status == RRC_OK);
	rrc_close(c);
	CHECK(fs_join(&fs) == 0);
	return 0;
}

/*
 * An ERROR with request id 0 ends the connection: every unanswered publish is answered with its
 * code, and the next send opens the link again.
 */
static int test_node_ends_connection(void)
{
	fs_t fs = {0};
	rrc_conn_t *c = NULL;
	rrc_publish_done_t d[2];
	uint8_t pushed[RR_NET_ERROR_BYTES];
	rr_net_error_t e = {0, RR_NET_ERR_NOT_ACCEPTING};

	rr_net_error_encode(&e, pushed);
	CHECK(fs_listen(&fs) == 0);

	const fs_step_t steps[] = {
	    ACCEPT(), EXPECT(), EXPECT(), SEND(RR_NET_FRAME_ERROR, pushed, sizeof(pushed)),
	    CLOSE(),  ACCEPT(), EXPECT(), SEND(RR_NET_FRAME_PUBLISH_OK, ok[3], sizeof(ok[3])),
	    END()};

	CHECK(start(&fs, steps, COUNT(steps), &c) == 0);
	CHECK(send_tag(c, 1) == RRC_OK && send_tag(c, 2) == RRC_OK);
	CHECK(poll_all(c, d, 2) == 0);
	CHECK(d[0].tag == 1 && d[0].status == RRC_ERR_SERVER);
	CHECK(d[0].server_error == RRC_SRV_NOT_ACCEPTING);
	CHECK(d[1].tag == 2 && d[1].status == RRC_ERR_SERVER);
	CHECK(d[1].server_error == RRC_SRV_NOT_ACCEPTING);
	CHECK(rrc_last_server_error(c) == RRC_SRV_NOT_ACCEPTING);
	CHECK(send_tag(c, 3) == RRC_OK);
	CHECK(poll_all(c, d, 1) == 0 && d[0].tag == 3 && d[0].status == RRC_OK);
	CHECK(d[0].server_error == RRC_SRV_NONE);
	rrc_close(c);
	CHECK(fs_join(&fs) == 0);
	return 0;
}

/* An answer for another request id breaks the link: it and every later one are a protocol error. */
static int test_wrong_answer(uint8_t type, const uint8_t *body, size_t len)
{
	fs_t fs = {0};
	rrc_conn_t *c = NULL;
	rrc_publish_done_t d[2];

	CHECK(fs_listen(&fs) == 0);

	/* The client drops the link at the wrong answer: no clean TLS end follows. */
	const fs_step_t steps[] = {ACCEPT(), EXPECT(), EXPECT(), SEND(type, body, len)};

	CHECK(start(&fs, steps, COUNT(steps), &c) == 0);
	CHECK(send_tag(c, 1) == RRC_OK && send_tag(c, 2) == RRC_OK);
	CHECK(poll_all(c, d, 2) == 0);
	CHECK(d[0].status == RRC_ERR_PROTOCOL && d[1].status == RRC_ERR_PROTOCOL);
	rrc_close(c);
	CHECK(fs_join(&fs) == 0);
	return 0;
}

/* Only the first answer is waited for; poll gives nothing when nothing has come yet. */
/* The rejection strings: "" before any, the longest name and text whole, then kept by the conn. */
static int test_rejection_strings(void)
{
	fs_t fs = {0};
	rrc_conn_t *c = NULL;
	const rrc_publish_done_t *d = NULL;
	const rrc_rejection_t *j = NULL;

	CHECK(fs_listen(&fs) == 0);

	const fs_step_t steps[] = {
	    ACCEPT(), EXPECT(), SEND(RR_NET_FRAME_EXT_REJECTED, rejected_max, rejected_max_len), END()};

	CHECK(start(&fs, steps, COUNT(steps), &c) == 0);
	j = rrc_last_rejection(c);
	CHECK(j->code == 0 && j->ext != NULL && j->ext[0] == '\0' && j->text != NULL &&
	      j->text[0] == '\0');
	CHECK(send_tag(c, 1) == RRC_OK);
	CHECK(rrc_publish_poll(c, 2000, &d) == RRC_OK && d != NULL && d->status == RRC_ERR_REJECTED);
	CHECK(rrc_last_rejection(c) == j && j->code == 9);
	CHECK(strlen(j->ext) == RRC_EXT_NAME_MAX && j->ext[0] == 'e' &&
	      j->ext[RRC_EXT_NAME_MAX - 1] == 'e');
	CHECK(strlen(j->text) == RRC_EXT_TEXT_MAX - 1u && j->text[RRC_EXT_TEXT_MAX - 2u] == 't');
	rrc_close(c);
	CHECK(fs_join(&fs) == 0);
	return 0;
}

static int test_wait(void)
{
	fs_t fs = {0};
	rrc_conn_t *c = NULL;
	const rrc_publish_done_t *d = NULL;

	CHECK(fs_listen(&fs) == 0);

	const fs_step_t steps[] = {ACCEPT(), EXPECT(), SLEEP(300),
	                           SEND(RR_NET_FRAME_PUBLISH_OK, ok[1], sizeof(ok[1])), END()};

	CHECK(start(&fs, steps, COUNT(steps), &c) == 0);
	CHECK(rrc_publish_poll(c, 0, &d) == RRC_OK && d == NULL);
	CHECK(send_tag(c, 1) == RRC_OK);
	CHECK(rrc_publish_poll(c, 0, &d) == RRC_OK && d == NULL);
	CHECK(rrc_publish_poll(c, 2000, &d) == RRC_OK && d != NULL && d->status == RRC_OK);
	rrc_close(c);
	CHECK(fs_join(&fs) == 0);
	return 0;
}

/* An SSL error the caller left queued does not turn a write timeout into RRC_ERR_IO. */
static int test_stale_error_write_timeout(void)
{
	static uint8_t big[(1u << 20) - 4096u];
	fs_t fs = {0};
	rrc_options_t *o = NULL;
	rrc_conn_t *c = NULL;
	rrc_status_t st = RRC_OK;
	uint64_t sent = 0;

	CHECK(fs_listen(&fs) == 0);

	/* The server never reads: the window of 1 MB messages is more than the socket buffers take. */
	const fs_step_t steps[] = {ACCEPT(), SLEEP(1500)};

	CHECK(fs_start(&fs, FAKE "/server.crt", FAKE "/server.key", FAKE "/ca.crt", steps,
	               COUNT(steps)) == 0);
	CHECK(rrc_options_new(&o) == RRC_OK);
	CHECK(rrc_options_set_node(o, "127.0.0.1", fs.port) == RRC_OK);
	CHECK(rrc_options_set_tls(o, FAKE "/user.crt", FAKE "/user.key", FAKE "/ca.crt") == RRC_OK);
	CHECK(rrc_options_set_timeout_ms(o, 300) == RRC_OK);
	CHECK(rrc_connect(o, &c) == RRC_OK);
	rrc_options_free(o);
	ERR_raise(ERR_LIB_SSL, SSL_R_BAD_LENGTH);

	while (st == RRC_OK && sent < WINDOW) {
		st = rrc_publish_send(c, "orders", msg_id, NULL, 0, big, sizeof(big), NULL, 0, sent);
		sent++;
	}

	ERR_clear_error();
	rrc_close(c);
	CHECK(fs_join(&fs) == 0);
	CHECK(st == RRC_ERR_TIMEOUT);
	return 0;
}

/* Closing a link that the node reset leaves no OpenSSL error on the caller's thread. */
static int test_close_after_reset(void)
{
	fs_t fs = {0};
	rrc_conn_t *c = NULL;

	CHECK(fs_listen(&fs) == 0);

	/* The publish is never read, so the close resets the connection. */
	const fs_step_t steps[] = {ACCEPT(), SLEEP(100), CLOSE()};

	CHECK(start(&fs, steps, COUNT(steps), &c) == 0);
	CHECK(send_tag(c, 1) == RRC_OK);
	CHECK(fs_join(&fs) == 0);
	rr_clock_sleep_ms(200);
	ERR_clear_error();
	rrc_close(c);
	CHECK(ERR_peek_error() == 0);
	return 0;
}

/* Bad arguments send nothing and use no request id. */
static int test_args(void)
{
	fs_t fs = {0};
	rrc_conn_t *c = NULL;
	rrc_publish_done_t d[1];
	const rrc_publish_done_t *one = NULL;
	const uint8_t zero[RRC_ID_BYTES] = {0};
	const char *host = NULL;
	uint16_t port = 0;

	CHECK(fs_listen(&fs) == 0);

	const fs_step_t steps[] = {ACCEPT(), EXPECT(),
	                           SEND(RR_NET_FRAME_PUBLISH_OK, ok[1], sizeof(ok[1])), END()};

	CHECK(start(&fs, steps, COUNT(steps), &c) == 0);
	CHECK(rrc_publish_send(NULL, "orders", msg_id, NULL, 0, NULL, 0, NULL, 0, 0) == RRC_ERR_ARG);
	CHECK(rrc_publish_send(c, "orders", zero, NULL, 0, NULL, 0, NULL, 0, 0) == RRC_ERR_ARG);
	CHECK(rrc_publish_send(c, NULL, msg_id, NULL, 0, NULL, 0, NULL, 0, 0) == RRC_ERR_ARG);
	CHECK(rrc_publish_send(c, "orders", msg_id, NULL, 1, NULL, 0, NULL, 0, 0) == RRC_ERR_ARG);
	CHECK(rrc_publish_poll(NULL, 0, &one) == RRC_ERR_ARG);
	CHECK(rrc_publish_poll(c, 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_redirect_target(NULL, &host, &port) == RRC_ERR_ARG);
	CHECK(rrc_publish_pending(NULL) == 0 && rrc_publish_pending(c) == 0);
	CHECK(send_tag(c, 1) == RRC_OK);
	CHECK(poll_all(c, d, 1) == 0 && d[0].status == RRC_OK);
	CHECK(strcmp(rrc_strerror(RRC_ERR_FULL), "unknown status") != 0 &&
	      strcmp(rrc_strerror(RRC_ERR_PENDING), "unknown status") != 0 &&
	      strcmp(rrc_strerror(RRC_ERR_REDIRECT), "unknown status") != 0);
	rrc_close(c);
	CHECK(fs_join(&fs) == 0);
	return 0;
}

static int setup(void)
{
	const uint8_t st_ok = RR_NET_MSG_OK;
	const uint8_t st_conflict = RR_NET_MSG_CONFLICT;
	rr_net_error_t e = {2, RR_NET_ERR_DENIED};
	rr_net_ext_rejected_t j = {3, 7, "audit", "no owner"};
	rr_net_redirect_t r = {.request_id = 4,
	                       .term = 3,
	                       .port = 7001,
	                       .host = "10.0.0.2",
	                       .group_id = 9,
	                       .role = RR_NET_REDIRECT_LEADER};
	rrt_ca_t ca;
	size_t len = 0;
	int rc = 1;

	for (uint32_t i = 1; i < WINDOW + 3u; i++) {
		rr_net_publish_ok_encode(i, &st_ok, 1, ok[i], &len);
	}

	rr_net_publish_ok_encode(5, &st_conflict, 1, conflict, &len);
	rr_net_publish_ok_encode(1, &st_conflict, 1, conflict_first, &len);
	rr_net_error_encode(&e, denied);
	CHECK(rr_net_ext_rejected_encode(&j, rejected, &rejected_len) == RR_OK);

	rr_net_ext_rejected_t jmax = {1, 9, "", ""};

	memset(jmax.ext, 'e', RRC_EXT_NAME_MAX);
	memset(jmax.text, 't', RRC_EXT_TEXT_MAX - 1u);
	CHECK(rr_net_ext_rejected_encode(&jmax, rejected_max, &rejected_max_len) == RR_OK);
	CHECK(rr_net_redirect_encode(&r, redirect, &redirect_len) == RR_OK);

	if (rr_dir_create_all(FAKE) == RR_OK && rrt_ca_create(&ca, "rr publish async test ca") == 0) {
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
	CHECK(test_args() == 0);
	CHECK(test_answers_in_order() == 0);
	CHECK(test_full_and_pending() == 0);
	CHECK(test_lost_link() == 0);
	CHECK(test_node_ends_connection() == 0);
	CHECK(test_wrong_answer(RR_NET_FRAME_PUBLISH_OK, ok[2], sizeof(ok[2])) == 0);
	CHECK(test_wrong_answer(RR_NET_FRAME_ERROR, denied, sizeof(denied)) == 0);
	CHECK(test_wrong_answer(RR_NET_FRAME_EXT_REJECTED, rejected, rejected_len) == 0);
	CHECK(test_wrong_answer(RR_NET_FRAME_REDIRECT, redirect, redirect_len) == 0);
	CHECK(test_wait() == 0);
	CHECK(test_rejection_strings() == 0);
	CHECK(test_poll_pointer() == 0);
	CHECK(test_stale_error_write_timeout() == 0);
	CHECK(test_close_after_reset() == 0);
	puts("publish_async: ok");
	return 0;
}
