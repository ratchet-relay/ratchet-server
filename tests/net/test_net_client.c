/* SPDX-License-Identifier: AGPL-3.0-only */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/err.h>
#include <poll.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "ratchet/abi/ext.h"
#include "ratchet/abi/rr_ext_hooks.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/limits.h"
#include "ratchet/core/log.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/frame.h"
#include "ratchet/net/peers.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/dl.h"
#include "ratchet/platform/fd_limit.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/platform/socket.h"
#include "ratchet/platform/thread.h"
#include "testclient.h"
#include "testpki.h"
#include "testport.h"
#include "testtime.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR_NAME "testdata/client"
#define PREFIX "spiffe://rr.test/node/"
#define PRINCIPAL "spiffe://rr.test/client/a"
#define PRINCIPAL_MON "spiffe://rr.test/client/mon"
#define PRINCIPAL_ADM "spiffe://rr.test/client/adm"

static rrt_ca_t ca;
static rrt_ca_t other_ca;

static rr_mutex_t principal_mu; /* last_principal: loop threads write it */
static char last_principal[256];
static _Atomic unsigned handled;

/* Fill the reply with a TOPIC_CREATE_OK that repeats the request id. */
static void answer_create(rr_net_client_req_t *req)
{
	rr_net_topic_create_ok_t ok = {0, 7, 9};

	ok.request_id =
	    req->len >= 4 && req->type == RR_NET_FRAME_TOPIC_CREATE ? rr_get_le32(req->body) : 0;
	rr_net_topic_create_ok_encode(&ok, req->reply.body);
	req->reply.type = RR_NET_FRAME_TOPIC_CREATE_OK;
	req->reply.len = RR_NET_TOPIC_CREATE_OK_BYTES;
}

static _Atomic unsigned classified;

static int class_of(const char *principal)
{
	if (strcmp(principal, PRINCIPAL_ADM) == 0) {
		return RR_NET_CLASS_ADMIN;
	}

	return strcmp(principal, PRINCIPAL_MON) == 0 ? RR_NET_CLASS_MONITOR : RR_NET_CLASS_NORMAL;
}

/* Answers every TOPIC_CREATE with an OK that repeats the request id, and an ADMIT with a class. */
static int handle(void *ctx, uint64_t session_id, const char *principal, rr_net_client_req_t *req)
{
	(void) ctx;
	(void) session_id;

	if (req->kind == RR_NET_CLIENT_REQ_ADMIT) {
		classified++;
		req->cls = class_of(principal);
		return RR_NET_CLIENT_DONE;
	}

	rr_mutex_lock(&principal_mu);
	snprintf(last_principal, sizeof(last_principal), "%s", principal);
	rr_mutex_unlock(&principal_mu);
	handled++;
	answer_create(req);
	return RR_NET_CLIENT_DONE;
}

static bool last_principal_is(const char *principal)
{
	rr_mutex_lock(&principal_mu);
	bool same = strcmp(last_principal, principal) == 0;
	rr_mutex_unlock(&principal_mu);
	return same;
}

static int make_pki(void)
{
	CHECK(rr_dir_create_all(DIR_NAME) == RR_OK);
	CHECK(rrt_ca_create(&ca, "rr test ca") == 0);
	CHECK(rrt_ca_create(&other_ca, "other ca") == 0);
	CHECK(rrt_ca_write(&ca, DIR_NAME "/ca.crt") == 0);
	CHECK(rrt_issue(&ca, PREFIX "1", DIR_NAME "/server.crt", DIR_NAME "/server.key") == 0);
	CHECK(rrt_issue(&ca, PRINCIPAL, DIR_NAME "/client.crt", DIR_NAME "/client.key") == 0);
	CHECK(rrt_issue(&ca, PRINCIPAL_MON, DIR_NAME "/mon.crt", DIR_NAME "/mon.key") == 0);
	CHECK(rrt_issue(&ca, PRINCIPAL_ADM, DIR_NAME "/adm.crt", DIR_NAME "/adm.key") == 0);
	CHECK(rrt_issue(&ca, PREFIX "2", DIR_NAME "/node2.crt", DIR_NAME "/node2.key") == 0);
	CHECK(rrt_issue(&ca, "https://example.org/x", DIR_NAME "/web.crt", DIR_NAME "/web.key") == 0);
	CHECK(rrt_issue(&other_ca, PRINCIPAL, DIR_NAME "/rogue.crt", DIR_NAME "/rogue.key") == 0);
	return 0;
}

static int start(const rr_net_client_hooks_t *hooks, rr_net_peers_t **p, uint16_t *port)
{
	rr_net_peers_config_t cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.node_id = 1;
	cfg.listen_addr = "127.0.0.1";
	cfg.cert_path = DIR_NAME "/server.crt";
	cfg.key_path = DIR_NAME "/server.key";
	cfg.ca_path = DIR_NAME "/ca.crt";
	cfg.clients = hooks;
	CHECK(rr_net_peers_start(&cfg, p) == RR_OK);
	*port = rr_net_peers_port(*p);
	return 0;
}

static int open_client(rrt_client_t *c, uint16_t port, const char *name)
{
	char cert[128];
	char key[128];

	snprintf(cert, sizeof(cert), DIR_NAME "/%s.crt", name);
	snprintf(key, sizeof(key), DIR_NAME "/%s.key", name);
	return rrt_client_open(c, port, cert, key, DIR_NAME "/ca.crt");
}

static int send_hello(rrt_client_t *c, uint16_t version)
{
	uint8_t body[RR_NET_CLIENT_HELLO_BYTES];
	rr_net_client_hello_t h = {version, 0};

	rr_net_client_hello_encode(&h, body);
	return rrt_client_send_frame(c, RR_NET_FRAME_CLIENT_HELLO, body, sizeof(body));
}

/* The next frame is the SERVER_HELLO. */
static int expect_hello(rrt_client_t *c, rr_net_server_hello_t *h)
{
	uint8_t type = 0;
	uint8_t body[64];
	size_t len = 0;

	CHECK(rrt_client_recv_frame(c, &type, body, sizeof(body), &len) == 0);
	CHECK(type == RR_NET_FRAME_SERVER_HELLO);
	CHECK(rr_net_server_hello_decode(body, len, h) == RR_OK);
	return 0;
}

/* The next frame is a VERSION_REFUSED with this node's versions. */
static int expect_refused(rrt_client_t *c)
{
	uint8_t type = 0;
	uint8_t body[64];
	size_t len = 0;
	rr_net_version_refused_t v;

	CHECK(rrt_client_recv_frame(c, &type, body, sizeof(body), &len) == 0);
	CHECK(type == RR_NET_FRAME_VERSION_REFUSED);
	CHECK(rr_net_version_refused_decode(body, len, &v) == RR_OK);
	CHECK(v.min == RR_NET_CLIENT_VERSION_MIN && v.max == RR_NET_CLIENT_VERSION);
	return 0;
}

static int expect_error(rrt_client_t *c, uint16_t code)
{
	uint8_t type = 0;
	uint8_t body[64];
	size_t len = 0;
	rr_net_error_t e;

	CHECK(rrt_client_recv_frame(c, &type, body, sizeof(body), &len) == 0);
	CHECK(type == RR_NET_FRAME_ERROR && rr_net_error_decode(body, len, &e) == RR_OK);
	CHECK(e.code == code);
	return 0;
}

/* The server closed the connection, or the TLS handshake failed. */
static int expect_closed(rrt_client_t *c)
{
	uint8_t type = 0;
	uint8_t body[64];
	size_t len = 0;

	CHECK(rrt_client_recv_frame(c, &type, body, sizeof(body), &len) != 0);
	return 0;
}

static int send_topic_create(rrt_client_t *c, uint32_t request_id)
{
	rr_net_topic_create_t m = {0};
	uint8_t body[RR_NET_TOPIC_CREATE_MAX_BYTES];
	size_t len = 0;

	m.request_id = request_id;
	m.partition_count = 2;
	snprintf(m.name, sizeof(m.name), "orders");
	CHECK(rr_net_topic_create_encode(&m, body, &len) == RR_OK);
	return rrt_client_send_frame(c, RR_NET_FRAME_TOPIC_CREATE, body, len);
}

static int test_handshake_and_request(uint16_t port)
{
	rrt_client_t c;
	rr_net_server_hello_t h;
	uint8_t type = 0;
	uint8_t body[64];
	size_t len = 0;
	rr_net_topic_create_ok_t ok;

	CHECK(open_client(&c, port, "client") == 0);
	CHECK(send_hello(&c, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_hello(&c, &h) == 0);
	CHECK(h.version == RR_NET_CLIENT_VERSION && h.session_id >= 1 && h.max_message_bytes > 0);

	CHECK(send_topic_create(&c, 4242) == 0);
	CHECK(rrt_client_recv_frame(&c, &type, body, sizeof(body), &len) == 0);
	CHECK(type == RR_NET_FRAME_TOPIC_CREATE_OK);
	CHECK(rr_net_topic_create_ok_decode(body, len, &ok) == RR_OK);
	CHECK(ok.request_id == 4242 && ok.topic_id == 7 && ok.index == 9);

	/* The principal is the SPIFFE ID of the certificate. */
	CHECK(last_principal_is(PRINCIPAL));

	/* A second request on the same connection works. */
	CHECK(send_topic_create(&c, 4243) == 0);
	CHECK(rrt_client_recv_frame(&c, &type, body, sizeof(body), &len) == 0);
	CHECK(rr_net_topic_create_ok_decode(body, len, &ok) == RR_OK && ok.request_id == 4243);
	rrt_client_close(&c);
	return 0;
}

/* The handshake fails, or the server closes the connection before any request. */
static int refused(uint16_t port, const char *name)
{
	rrt_client_t c;
	unsigned before = handled;

	if (open_client(&c, port, name) == 0) {
		/* TLS 1.3 checks the client certificate late, so the hello write can fail. */
		if (send_hello(&c, RR_NET_CLIENT_VERSION) == 0) {
			CHECK(expect_closed(&c) == 0);
		}

		rrt_client_close(&c);
	}

	CHECK(handled == before);
	return 0;
}

/*
 * A refused certificate (cert NULL: none) with the hello already sent: the client reads the alert
 * and a close, and the node reads until the client closes, so what the client sends gets no reset.
 */
static int refusal_keeps_the_alert(uint16_t port, const char *cert, int alert)
{
	rrt_client_t c;
	uint8_t junk[1024];
	uint8_t b = 0;
	size_t n = 0;

	memset(junk, 0, sizeof(junk));

	if (cert != NULL) {
		CHECK(open_client(&c, port, cert) == 0);
	} else {
		CHECK(rrt_client_open(&c, port, NULL, NULL, DIR_NAME "/ca.crt") == 0);
	}

	CHECK(send_hello(&c, RR_NET_CLIENT_VERSION) == 0);
	ERR_clear_error();
	CHECK(SSL_read_ex(c.ssl, &b, 1, &n) != 1);
	CHECK(ERR_GET_REASON(ERR_peek_error()) == alert);
	ERR_clear_error();
	CHECK(recv(c.fd, &b, 1, 0) == 0);

	for (int i = 0; i < 20; i++) {
		struct timespec ts = {0, 10 * 1000000L};

		CHECK(send(c.fd, junk, sizeof(junk), 0) == (ssize_t) sizeof(junk));
		nanosleep(&ts, NULL);
	}

	CHECK(recv(c.fd, &b, 1, 0) == 0);
	rrt_client_close(&c);
	return 0;
}

/* A failed handshake that is not a refused certificate closes at once: more bytes get a reset. */
static int junk_closes_at_once(uint16_t port)
{
	static const char probe[] = "GET / HTTP/1.0\r\n\r\n";
	struct sockaddr_in sa;
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	bool reset = false;

	CHECK(fd >= 0);
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);
	CHECK(inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr) == 1);
	CHECK(connect(fd, (struct sockaddr *) &sa, sizeof(sa)) == 0);

	/* Well inside the 1 s handshake deadline, which would end a wait too. */
	for (int i = 0; i < 50 && !reset; i++) {
		struct timespec ts = {0, 10 * 1000000L};

		reset = send(fd, probe, sizeof(probe) - 1u, 0) < 0;
		nanosleep(&ts, NULL);
	}

	close(fd);
	CHECK(reset);
	return 0;
}

static int test_refusal_keeps_the_alert(uint16_t port)
{
	CHECK(refusal_keeps_the_alert(port, "rogue", SSL_R_TLSV1_ALERT_UNKNOWN_CA) == 0);
	CHECK(refusal_keeps_the_alert(port, NULL, SSL_R_TLSV13_ALERT_CERTIFICATE_REQUIRED) == 0);
	CHECK(junk_closes_at_once(port) == 0);
	return 0;
}

static int test_refusals(uint16_t port)
{
	rrt_client_t c;
	unsigned before = handled;
	uint8_t junk[RR_NET_FRAME_HEADER_BYTES];

	/* A version below the lowest gets the node's versions and a close. */
	CHECK(open_client(&c, port, "client") == 0);
	CHECK(send_hello(&c, 0) == 0);
	CHECK(expect_refused(&c) == 0);
	CHECK(expect_closed(&c) == 0);
	rrt_client_close(&c);

	/* A request before the hello ends the connection. */
	CHECK(open_client(&c, port, "client") == 0);
	CHECK(send_topic_create(&c, 1) == 0);
	CHECK(expect_closed(&c) == 0);
	rrt_client_close(&c);

	/* A hello whose body is above the limit before the handshake is refused on the header. */
	memset(junk, 0, sizeof(junk));
	junk[0] = (uint8_t) RR_NET_FRAME_VERSION;
	junk[1] = (uint8_t) RR_NET_FRAME_CLIENT_HELLO;
	rr_put_le32(junk + 4, RR_NET_CLIENT_PREAUTH_MAX + 1u);
	CHECK(open_client(&c, port, "client") == 0);
	CHECK(rrt_client_send(&c, junk, sizeof(junk)) == 0);
	CHECK(expect_closed(&c) == 0);
	rrt_client_close(&c);

	/* A client certificate cannot take the node path, even with a node's HELLO. */
	CHECK(open_client(&c, port, "client") == 0);

	uint8_t hello[RR_NET_HELLO_BYTES];
	rr_net_hello_t nh = {2, false};

	rr_net_hello_encode(&nh, hello);
	CHECK(rrt_client_send_frame(&c, RR_NET_FRAME_HELLO, hello, sizeof(hello)) == 0);
	CHECK(expect_closed(&c) == 0);
	rrt_client_close(&c);

	/* A certificate with no SPIFFE ID has no principal. */
	CHECK(open_client(&c, port, "web") == 0);
	CHECK(send_hello(&c, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_closed(&c) == 0);
	rrt_client_close(&c);

	/* A certificate from another CA never gets through the handshake. */
	CHECK(refused(port, "rogue") == 0);
	CHECK(test_refusal_keeps_the_alert(port) == 0);

	/* After the handshake: a second hello, a bad CRC and an unknown type end the connection. */
	rr_net_server_hello_t h;

	CHECK(open_client(&c, port, "client") == 0);
	CHECK(send_hello(&c, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_hello(&c, &h) == 0);
	CHECK(send_hello(&c, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_closed(&c) == 0);
	rrt_client_close(&c);

	CHECK(open_client(&c, port, "client") == 0);
	CHECK(send_hello(&c, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_hello(&c, &h) == 0);

	uint8_t frame[RR_NET_FRAME_HEADER_BYTES + 4];

	memset(frame, 0, sizeof(frame));
	rr_net_client_frame_build(frame, RR_NET_FRAME_TOPIC_CREATE, frame + RR_NET_FRAME_HEADER_BYTES,
	                          4);
	frame[RR_NET_FRAME_HEADER_BYTES] ^= 0xff;
	CHECK(rrt_client_send(&c, frame, sizeof(frame)) == 0);
	CHECK(expect_closed(&c) == 0);
	rrt_client_close(&c);

	/* None of these reached the server hook. */
	CHECK(handled == before);
	return 0;
}

/* A leaf signed by "by", written as name.crt and name.key, with the chain CAs after it. */
static int issue_chain(const rrt_ca_t *by, const rrt_ca_t *const *chain, size_t n, const char *uri,
                       const char *name)
{
	char cert[128];
	char key[128];

	snprintf(cert, sizeof(cert), DIR_NAME "/%s.crt", name);
	snprintf(key, sizeof(key), DIR_NAME "/%s.key", name);
	CHECK(rrt_issue(by, uri, cert, key) == 0);

	for (size_t i = 0; i < n; i++) {
		CHECK(rrt_ca_append(chain[i], cert) == 0);
	}

	return 0;
}

/* The client connects with a hello and one request, and the server sees the principal. */
static int connects_as(uint16_t port, const char *name, const char *principal)
{
	rrt_client_t c;
	rr_net_server_hello_t h;
	uint8_t type = 0;
	uint8_t body[64];
	size_t len = 0;

	CHECK(open_client(&c, port, name) == 0);
	CHECK(send_hello(&c, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_hello(&c, &h) == 0);
	CHECK(send_topic_create(&c, 77) == 0);
	CHECK(rrt_client_recv_frame(&c, &type, body, sizeof(body), &len) == 0);
	CHECK(type == RR_NET_FRAME_TOPIC_CREATE_OK);
	rrt_client_close(&c);
	CHECK(last_principal_is(principal));
	return 0;
}

/* Client certificates from an intermediate CA under the client CA (rr_certgen intermediate). */
static int test_intermediate_client(uint16_t port)
{
	static rrt_ca_t mid;
	static rrt_ca_t deep;
	static rrt_ca_t scoped;
	const rrt_ca_t *one[1] = {&mid};
	const rrt_ca_t *two[2] = {&deep, &mid};
	const rrt_ca_t *sc[1] = {&scoped};

	CHECK(rrt_ca_create_sub(&mid, &ca, "ui intermediate", 0, NULL) == 0);
	CHECK(rrt_ca_create_sub(&deep, &mid, "second level", -1, NULL) == 0);
	CHECK(rrt_ca_create_sub(&scoped, &ca, "ui scoped", 0, "rr.test") == 0);

	CHECK(issue_chain(&mid, one, 1, "spiffe://rr.test/ui/alice", "alice") == 0);
	CHECK(connects_as(port, "alice", "spiffe://rr.test/ui/alice") == 0);

	/* Without the intermediate in its file the leaf does not chain to the CA. */
	CHECK(issue_chain(&mid, NULL, 0, "spiffe://rr.test/ui/lone", "lone") == 0);
	CHECK(refused(port, "lone") == 0);

	/* The node name space stays closed to client certificates. */
	CHECK(issue_chain(&mid, one, 1, PREFIX "9", "midnode") == 0);
	CHECK(refused(port, "midnode") == 0);

	/* pathlen 0: a CA under the intermediate signs nothing that the server takes. */
	CHECK(issue_chain(&deep, two, 2, "spiffe://rr.test/ui/deep", "deep") == 0);
	CHECK(refused(port, "deep") == 0);

	/* The name constraint holds the intermediate to its trust domain. */
	CHECK(issue_chain(&scoped, sc, 1, "spiffe://rr.test/ui/bob", "bob") == 0);
	CHECK(connects_as(port, "bob", "spiffe://rr.test/ui/bob") == 0);
	CHECK(issue_chain(&scoped, sc, 1, "spiffe://other.test/ui/eve", "eve") == 0);
	CHECK(refused(port, "eve") == 0);

	rrt_ca_free(&mid);
	rrt_ca_free(&deep);
	rrt_ca_free(&scoped);
	return 0;
}

static int test_live_limits(void)
{
	rr_net_client_hooks_t hooks = {.handle = handle,
	                               .max_connections = 3,
	                               .max_message_bytes = 1u << 20,
	                               .txn_max_messages = 100};
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;
	rrt_client_t a;
	rrt_client_t b;
	rrt_client_t c;
	rrt_client_t d;
	rr_net_server_hello_t h;
	rr_net_client_limits_t lim = {0, 1, 0, 7, 0, false, 0, 0, 5};

	CHECK(start(&hooks, &p, &port) == 0);
	CHECK(open_client(&a, port, "client") == 0 && send_hello(&a, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_hello(&a, &h) == 0 && h.txn_max_messages == 100 && h.max_in_flight == 1);

	/* A lower limit refuses the next connection. The open one stays. */
	rr_net_peers_set_client_limits(p, &lim);
	CHECK(open_client(&b, port, "client") == 0 && send_hello(&b, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_error(&b, RR_NET_ERR_TOO_MANY_CONNECTIONS) == 0);
	rrt_client_close(&b);

	/* A limit above the start value is held at the start value. New hellos show the new values. */
	lim.max_connections = 9;
	rr_net_peers_set_client_limits(p, &lim);
	CHECK(open_client(&b, port, "client") == 0 && send_hello(&b, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_hello(&b, &h) == 0 && h.txn_max_messages == 7 && h.max_in_flight == 5);
	CHECK(open_client(&c, port, "client") == 0 && send_hello(&c, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_hello(&c, &h) == 0);
	CHECK(open_client(&d, port, "client") == 0 && send_hello(&d, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_error(&d, RR_NET_ERR_TOO_MANY_CONNECTIONS) == 0);

	rrt_client_close(&d);
	rrt_client_close(&c);
	rrt_client_close(&b);
	rrt_client_close(&a);
	rr_net_peers_stop(p);
	return 0;
}

static int test_connection_limit(void)
{
	rr_net_client_hooks_t hooks = {
	    .handle = handle, .max_connections = 2, .max_message_bytes = 1u << 20};
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;
	rrt_client_t a;
	rrt_client_t b;
	rrt_client_t over;
	rr_net_server_hello_t h;

	CHECK(start(&hooks, &p, &port) == 0);
	CHECK(open_client(&a, port, "client") == 0 && send_hello(&a, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_hello(&a, &h) == 0);
	CHECK(open_client(&b, port, "client") == 0 && send_hello(&b, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_hello(&b, &h) == 0);

	/* The third connection gets an error code and a close. The first two still work. */
	CHECK(open_client(&over, port, "client") == 0 && send_hello(&over, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_error(&over, RR_NET_ERR_TOO_MANY_CONNECTIONS) == 0);
	rrt_client_close(&over);
	CHECK(send_topic_create(&a, 5) == 0);

	uint8_t type = 0;
	uint8_t body[64];
	size_t len = 0;

	CHECK(rrt_client_recv_frame(&a, &type, body, sizeof(body), &len) == 0);
	CHECK(type == RR_NET_FRAME_TOPIC_CREATE_OK);

	/* A slot is free again after a client leaves. */
	rrt_client_close(&b);

	struct timespec ts = {0, 300 * 1000000L};

	nanosleep(&ts, NULL);
	CHECK(open_client(&over, port, "client") == 0 && send_hello(&over, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_hello(&over, &h) == 0);
	rrt_client_close(&over);
	rrt_client_close(&a);
	rr_net_peers_stop(p);
	return 0;
}

static int hello_ok(rrt_client_t *c, uint16_t port, const char *name)
{
	rr_net_server_hello_t h;

	CHECK(open_client(c, port, name) == 0 && send_hello(c, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_hello(c, &h) == 0);
	return 0;
}

/* One connection each for the normal, monitor and admin places. A class uses only its own. */
static int test_reserved_slots(void)
{
	rr_net_client_hooks_t hooks = {.handle = handle,
	                               .asks = RR_NET_CLIENT_ASK_ADMIT,
	                               .max_connections = 1,
	                               .reserved_monitor = 1,
	                               .reserved_admin = 1,
	                               .max_message_bytes = 1u << 20};
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;
	rrt_client_t a;
	rrt_client_t b;
	rrt_client_t m;
	rrt_client_t m2;
	rrt_client_t d;

	/* A normal client does not get a reserved place. A monitor client gets the monitor place. */
	CHECK(start(&hooks, &p, &port) == 0);
	CHECK(hello_ok(&a, port, "client") == 0);
	CHECK(classified == 0);
	CHECK(open_client(&b, port, "client") == 0 && send_hello(&b, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_error(&b, RR_NET_ERR_TOO_MANY_CONNECTIONS) == 0);
	rrt_client_close(&b);
	CHECK(classified == 1);
	rrt_client_close(&a);
	rr_net_peers_stop(p);

	/* A monitor client cannot use the admin place. */
	classified = 0;
	CHECK(start(&hooks, &p, &port) == 0);
	CHECK(hello_ok(&a, port, "client") == 0);
	CHECK(hello_ok(&m, port, "mon") == 0);
	CHECK(open_client(&m2, port, "mon") == 0 && send_hello(&m2, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_error(&m2, RR_NET_ERR_TOO_MANY_CONNECTIONS) == 0);
	rrt_client_close(&m2);
	rrt_client_close(&m);
	rrt_client_close(&a);
	rr_net_peers_stop(p);

	/* An admin client uses the admin place first and then the monitor place. */
	CHECK(start(&hooks, &p, &port) == 0);
	CHECK(hello_ok(&a, port, "client") == 0);
	CHECK(hello_ok(&m, port, "adm") == 0);
	CHECK(hello_ok(&m2, port, "adm") == 0);
	CHECK(open_client(&d, port, "mon") == 0 && send_hello(&d, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_error(&d, RR_NET_ERR_TOO_MANY_CONNECTIONS) == 0);
	rrt_client_close(&d);
	rrt_client_close(&m2);
	rrt_client_close(&m);
	rrt_client_close(&a);
	rr_net_peers_stop(p);
	return 0;
}

static int test_node_only_listener(void)
{
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;
	rrt_client_t c;

	CHECK(start(NULL, &p, &port) == 0);
	CHECK(open_client(&c, port, "client") == 0);
	CHECK(send_hello(&c, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_closed(&c) == 0);
	rrt_client_close(&c);
	rr_net_peers_stop(p);
	return 0;
}

/* Certificates for a listener with a node CA and a client CA. Node 5 expects node 2 to dial. */
static int make_split_pki(rrt_ca_t *node_ca, rrt_ca_t *client_ca)
{
	CHECK(rrt_ca_create(node_ca, "rr node ca") == 0);
	CHECK(rrt_ca_create(client_ca, "rr client ca") == 0);
	CHECK(rrt_ca_write(node_ca, DIR_NAME "/nodeca.crt") == 0);
	CHECK(rrt_ca_write(client_ca, DIR_NAME "/clientca.crt") == 0);
	CHECK(rrt_issue(node_ca, PREFIX "5", DIR_NAME "/s5.crt", DIR_NAME "/s5.key") == 0);
	CHECK(rrt_issue_node(node_ca, "127.0.0.1", 1, DIR_NAME "/n1.crt", DIR_NAME "/n1.key") == 0);
	CHECK(rrt_issue_node(node_ca, "127.0.0.1", 1, DIR_NAME "/n2good.crt", DIR_NAME "/n2good.key") ==
	      0);
	CHECK(rrt_issue_node(client_ca, "127.0.0.1", 1, DIR_NAME "/n2bad.crt", DIR_NAME "/n2bad.key") ==
	      0);
	CHECK(rrt_issue(client_ca, PRINCIPAL, DIR_NAME "/cgood.crt", DIR_NAME "/cgood.key") == 0);
	CHECK(rrt_issue(node_ca, PRINCIPAL, DIR_NAME "/cbad.crt", DIR_NAME "/cbad.key") == 0);
	CHECK(rrt_issue(client_ca, PREFIX "9", DIR_NAME "/cres.crt", DIR_NAME "/cres.key") == 0);
	return 0;
}

static int open_with(rrt_client_t *c, uint16_t port, const char *name)
{
	char cert[128];
	char key[128];

	snprintf(cert, sizeof(cert), DIR_NAME "/%s.crt", name);
	snprintf(key, sizeof(key), DIR_NAME "/%s.key", name);
	return rrt_client_open(c, port, cert, key, DIR_NAME "/nodeca.crt");
}

static int send_node_hello(rrt_client_t *c)
{
	uint8_t body[RR_NET_HELLO_BYTES];
	rr_net_hello_t h = {2, false};

	rr_net_hello_encode(&h, body);
	return rrt_client_send_frame(c, RR_NET_FRAME_HELLO, body, sizeof(body));
}

static int send_fragment(rrt_client_t *c, uint32_t group, const uint8_t *body, size_t len)
{
	uint8_t frame[RR_NET_FRAME_HEADER_BYTES + 16];

	CHECK(len <= 16);
	memcpy(frame + RR_NET_FRAME_HEADER_BYTES, body, len);
	rr_net_frame_header_encode_group(frame, group, RR_NET_FRAME_FRAGMENT,
	                                 frame + RR_NET_FRAME_HEADER_BYTES, (uint32_t) len);
	return rrt_client_send(c, frame, RR_NET_FRAME_HEADER_BYTES + len);
}

/* Only the node CA can vouch for a node, and a node name is never a client principal. */
static int test_separate_cas(void)
{
	rr_net_client_hooks_t hooks = {
	    .handle = handle, .max_connections = 4, .max_message_bytes = 1u << 20};
	rr_net_peer_t peer = {2, "127.0.0.1", 1};
	rr_net_peers_config_t cfg;
	rr_net_peers_t *p = NULL;
	rrt_ca_t node_ca;
	rrt_ca_t client_ca;
	rrt_client_t c;
	rr_net_server_hello_t h;

	CHECK(make_split_pki(&node_ca, &client_ca) == 0);
	memset(&cfg, 0, sizeof(cfg));
	cfg.node_id = 5;
	cfg.peers = &peer;
	cfg.peer_count = 1;
	cfg.listen_addr = "127.0.0.1";
	cfg.cert_path = DIR_NAME "/s5.crt";
	cfg.key_path = DIR_NAME "/s5.key";
	cfg.ca_path = DIR_NAME "/clientca.crt";
	cfg.peer_ca_path = DIR_NAME "/nodeca.crt";
	cfg.clients = &hooks;
	CHECK(rr_net_peers_start(&cfg, &p) == RR_OK);

	uint16_t port = rr_net_peers_port(p);

	/* A client certificate from the client CA is a client, and the server certificate is checked.
	 */
	CHECK(open_with(&c, port, "cgood") == 0 && send_hello(&c, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_hello(&c, &h) == 0);
	rrt_client_close(&c);

	/* A certificate from the node CA is not a client, whatever name it has. */
	CHECK(open_with(&c, port, "cbad") == 0 && send_hello(&c, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_closed(&c) == 0);
	rrt_client_close(&c);

	/* A client certificate with a node name is refused: that name is reserved. */
	CHECK(open_with(&c, port, "cres") == 0 && send_hello(&c, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_closed(&c) == 0);
	rrt_client_close(&c);

	/* A certificate from the client CA with the right node name cannot take the node path. */
	CHECK(open_with(&c, port, "n2bad") == 0 && send_node_hello(&c) == 0);
	CHECK(expect_closed(&c) == 0);
	rrt_client_close(&c);

	/* The same name from the node CA is node 2: the server can now send it a message. */
	CHECK(open_with(&c, port, "n2good") == 0 && send_node_hello(&c) == 0);

	rr_consensus_msg_t m = {0};
	uint8_t type = 0;
	uint8_t body[256];
	size_t len = 0;

	/* The server answers with its own HELLO: node 5, not fresh. */
	rr_net_hello_t reply;

	CHECK(rrt_client_recv_frame(&c, &type, body, sizeof(body), &len) == 0);
	CHECK(type == RR_NET_FRAME_HELLO && rr_net_hello_decode(body, len, &reply) == RR_OK);
	CHECK(reply.node_id == 5 && !reply.fresh);

	m.type = RR_CONSENSUS_APPEND_RESP;
	m.term = 3;

	for (int i = 0; i < 5; i++) {
		struct timespec ts = {0, 100 * 1000000L};

		nanosleep(&ts, NULL);
		CHECK(rr_net_peers_send(p, 1, 2, &m) == RR_OK);
	}

	CHECK(rrt_client_recv_frame(&c, &type, body, sizeof(body), &len) == 0);
	CHECK(type == RR_NET_FRAME_CONSENSUS);
	rrt_client_close(&c);

	/* The fragments of one message must all name one group: a change ends the link. */
	static const uint8_t first[] = {RR_NET_FRAG_FIRST, 100, 0, 0, 0, 1, 2, 3, 4};
	static const uint8_t more[] = {RR_NET_FRAG_MORE, 5, 6, 7, 8};

	CHECK(open_with(&c, port, "n2good") == 0 && send_node_hello(&c) == 0);
	CHECK(rrt_client_recv_frame(&c, &type, body, sizeof(body), &len) == 0);
	CHECK(type == RR_NET_FRAME_HELLO);
	CHECK(send_fragment(&c, 1, first, sizeof(first)) == 0);
	CHECK(send_fragment(&c, 2, more, sizeof(more)) == 0);
	CHECK(rrt_client_set_timeout(&c, 3) == 0);

	uint64_t t0 = 0;
	uint64_t t1 = 0;

	CHECK(rr_clock_monotonic_us(&t0) == RR_OK);
	CHECK(expect_closed(&c) == 0);
	CHECK(rr_clock_monotonic_us(&t1) == RR_OK);
	CHECK(t1 - t0 < 2000000u);
	rrt_client_close(&c);

	rr_net_peers_stop(p);
	rrt_ca_free(&node_ca);
	rrt_ca_free(&client_ca);
	return 0;
}

static rr_status_t count_recv(void *ctx, uint32_t group_id, int32_t from,
                              const rr_consensus_msg_t *msg)
{
	(void) group_id;
	(void) from;
	(void) msg;
	(*(unsigned *) ctx)++;
	return RR_OK;
}

/*
 * Node 1 dials node 2 and sends for a while. The certificate of node 2 comes from issuer and names
 * the port that node 1 dials. Returns how many messages node 2 received.
 */
static int dial_count(const rrt_ca_t *issuer, unsigned *received)
{
	rr_net_peers_config_t cfg;
	rr_net_peers_t *n1 = NULL;
	rr_net_peers_t *n2 = NULL;
	rr_net_peer_t peer = {2, "127.0.0.1", 0};
	rr_net_peer_t back = {1, "127.0.0.1", 1};
	rr_consensus_msg_t m = {0};
	uint16_t port = rrt_port_reserve();

	CHECK(port != 0);
	CHECK(rrt_issue_node(issuer, "127.0.0.1", port, DIR_NAME "/dial2.crt", DIR_NAME "/dial2.key") ==
	      0);
	peer.port = port;
	memset(&cfg, 0, sizeof(cfg));
	cfg.node_id = 2;
	cfg.listen_addr = "127.0.0.1";
	cfg.listen_port = port;
	cfg.cert_path = DIR_NAME "/dial2.crt";
	cfg.key_path = DIR_NAME "/dial2.key";
	cfg.ca_path = DIR_NAME "/nodeca.crt";
	cfg.peers = &back;
	cfg.peer_count = 1;
	CHECK(rr_net_peers_start(&cfg, &n2) == RR_OK);

	memset(&cfg, 0, sizeof(cfg));
	cfg.node_id = 1;
	cfg.peers = &peer;
	cfg.peer_count = 1;
	cfg.listen_addr = "127.0.0.1";
	cfg.cert_path = DIR_NAME "/n1.crt";
	cfg.key_path = DIR_NAME "/n1.key";
	cfg.ca_path = DIR_NAME "/clientca.crt";
	cfg.peer_ca_path = DIR_NAME "/nodeca.crt";
	CHECK(rr_net_peers_start(&cfg, &n1) == RR_OK);

	m.type = RR_CONSENSUS_APPEND_RESP;
	m.term = 3;
	*received = 0;

	for (int i = 0; i < 15; i++) {
		struct timespec ts = {0, 100 * 1000000L};

		nanosleep(&ts, NULL);
		CHECK(rr_net_peers_send(n1, 1, 2, &m) == RR_OK);
		CHECK(rr_net_peers_drain(n2, 64, count_recv, received) == RR_OK);
	}

	rr_net_peers_stop(n1);
	rr_net_peers_stop(n2);
	return 0;
}

/* A dialer takes a server as node 2 only if the node CA vouches for it. */
static int test_separate_cas_dial(void)
{
	rrt_ca_t node_ca;
	rrt_ca_t client_ca;
	unsigned received = 0;

	CHECK(make_split_pki(&node_ca, &client_ca) == 0);
	CHECK(dial_count(&node_ca, &received) == 0);
	CHECK(received > 0);
	CHECK(dial_count(&client_ca, &received) == 0);
	CHECK(received == 0);
	rrt_ca_free(&node_ca);
	rrt_ca_free(&client_ca);
	return 0;
}

static int test_stop_with_clients(void)
{
	rr_net_client_hooks_t hooks = {
	    .handle = handle, .max_connections = 4, .max_message_bytes = 1u << 20};
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;
	rrt_client_t c;
	rr_net_server_hello_t h;

	CHECK(start(&hooks, &p, &port) == 0);
	CHECK(open_client(&c, port, "client") == 0 && send_hello(&c, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_hello(&c, &h) == 0);

	/* Stopping the node ends the client thread even though the client stays connected. */
	rr_net_peers_stop(p);
	CHECK(expect_closed(&c) == 0);
	rrt_client_close(&c);
	return 0;
}

typedef int (*int1_fn)(int);

static int hook_count(const rr_dl_t *dl, int which)
{
	rr_dl_fn_t fn = NULL;

	if (rr_dl_sym(dl, "rr_test_ext_hook_count", &fn) != RR_OK) {
		return -1000;
	}

	return ((int1_fn) fn)(which);
}

static int wait_count(const rr_dl_t *dl, int which, int want)
{
	struct timespec ts = {0, 20 * 1000000L};

	for (int i = 0; i < 100 && hook_count(dl, which) != want; i++) {
		nanosleep(&ts, NULL);
	}

	return hook_count(dl, which) == want;
}

static int load_ext(const char *path, rr_ext_manager_t **m)
{
	rr_ext_spec_t spec;

	spec.path = path;
	CHECK(rr_ext_load(&spec, 1, NULL, m) == RR_OK);
	return 0;
}

/* The hooks see an accepted connection, its end, and a connection over the limit. */
static int test_accept_hooks(void)
{
	rr_net_client_hooks_t hooks = {
	    .handle = handle, .max_connections = 1, .max_message_bytes = 1u << 20};
	rr_ext_manager_t *m = NULL;
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;
	rrt_client_t a;
	rrt_client_t over;
	rr_net_server_hello_t h;
	rr_dl_t dl;

	CHECK(rr_dl_open(EXT_GOOD, &dl) == RR_OK);
	CHECK(load_ext(EXT_GOOD, &m) == 0);
	CHECK(start(&hooks, &p, &port) == 0);
	CHECK(open_client(&a, port, "client") == 0 && send_hello(&a, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_hello(&a, &h) == 0);
	CHECK(wait_count(&dl, 1, 1) && hook_count(&dl, 3) == RR_EXT_ACCEPT_OK);
	CHECK(hook_count(&dl, 4) == 0);

	CHECK(open_client(&over, port, "client") == 0 && send_hello(&over, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_error(&over, RR_NET_ERR_TOO_MANY_CONNECTIONS) == 0);
	rrt_client_close(&over);
	CHECK(wait_count(&dl, 1, 2) && hook_count(&dl, 3) == RR_EXT_ACCEPT_AT_LIMIT);
	CHECK(hook_count(&dl, 4) == 1);
	CHECK(hook_count(&dl, 2) == 0);

	rrt_client_close(&a);
	CHECK(wait_count(&dl, 2, 1) && hook_count(&dl, 5) == 1);
	rr_net_peers_stop(p);
	rr_ext_unload(m);
	rr_dl_close(&dl);
	return 0;
}

/* A hook that rejects closes the connection with DENIED, and no session starts. */
static int test_accept_reject(void)
{
	rr_net_client_hooks_t hooks = {
	    .handle = handle, .max_connections = 4, .max_message_bytes = 1u << 20};
	rr_ext_manager_t *m = NULL;
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;
	rrt_client_t c;
	unsigned before = handled;
	rr_dl_t dl;

	CHECK(rr_dl_open(EXT_REJECT, &dl) == RR_OK);
	CHECK(load_ext(EXT_REJECT, &m) == 0);
	CHECK(start(&hooks, &p, &port) == 0);
	CHECK(open_client(&c, port, "client") == 0 && send_hello(&c, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_error(&c, RR_NET_ERR_DENIED) == 0);
	rrt_client_close(&c);
	CHECK(wait_count(&dl, 1, 1) && hook_count(&dl, 3) == RR_EXT_ACCEPT_REJECTED);
	CHECK(hook_count(&dl, 2) == 0 && handled == before);
	rr_net_peers_stop(p);
	rr_ext_unload(m);
	rr_dl_close(&dl);
	return 0;
}

/* A connection that does not finish the handshake within handshake_timeout is closed, and the
 * accept thread serves the next one. */
static int test_accept_deadline(void)
{
	rr_net_client_hooks_t hooks = {
	    .handle = handle, .max_connections = 8, .max_message_bytes = 1u << 20};
	rr_net_peers_config_t cfg;
	rr_net_peers_t *p = NULL;

	memset(&cfg, 0, sizeof(cfg));
	cfg.node_id = 1;
	cfg.listen_addr = "127.0.0.1";
	cfg.cert_path = DIR_NAME "/server.crt";
	cfg.key_path = DIR_NAME "/server.key";
	cfg.ca_path = DIR_NAME "/ca.crt";
	cfg.clients = &hooks;
	cfg.handshake_timeout_ms = 2000;
	CHECK(rr_net_peers_start(&cfg, &p) == RR_OK);

	uint16_t port = rr_net_peers_port(p);

	/* One byte every 200 ms, then silence: the limit counts the whole time. */
	for (int i = 0; i < 2; i++) {
		rr_socket_t raw;

		CHECK(rr_socket_connect("127.0.0.1", port, 2000, &raw) == RR_OK);

		long ms = rrt_raw_hold(raw.fd, i == 0, (long) rrt_ms(8000u));

		rr_socket_close(&raw);
		CHECK(ms >= 1500 && ms < (long) rrt_ms(5000u));
	}

	rrt_client_t c;
	rr_net_server_hello_t h;

	CHECK(open_client(&c, port, "client") == 0 && send_hello(&c, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_hello(&c, &h) == 0);
	rrt_client_close(&c);
	rr_net_peers_stop(p);
	return 0;
}

static uint64_t elapsed_ms(uint64_t start_us)
{
	uint64_t now = 0;

	return rr_clock_monotonic_us(&now) == RR_OK ? (now - start_us) / 1000u : UINT64_MAX;
}

static int start_timed(const rr_net_client_hooks_t *hooks, uint32_t handshake_ms,
                       rr_net_peers_t **p, uint16_t *port)
{
	rr_net_peers_config_t cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.node_id = 1;
	cfg.listen_addr = "127.0.0.1";
	cfg.cert_path = DIR_NAME "/server.crt";
	cfg.key_path = DIR_NAME "/server.key";
	cfg.ca_path = DIR_NAME "/ca.crt";
	cfg.clients = hooks;
	cfg.handshake_timeout_ms = handshake_ms;
	CHECK(rr_net_peers_start(&cfg, p) == RR_OK);
	*port = rr_net_peers_port(*p);
	return 0;
}

#define STALLED 40u /* more than the handshakes that may want CPU at once */

/* Connections that stall in their handshake do not hold up the connect of another client. */
static int test_stalled_handshake(void)
{
	rr_net_client_hooks_t hooks = {
	    .handle = handle, .max_connections = 64, .max_message_bytes = 1u << 20};
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;
	int stall[STALLED];
	struct timespec ts = {0, 100 * 1000000L};

	CHECK(start_timed(&hooks, (uint32_t) rrt_ms(4000u), &p, &port) == 0);

	for (size_t i = 0; i < STALLED; i++) {
		stall[i] = rrt_raw_stall(port);
		CHECK(stall[i] >= 0);
	}

	nanosleep(&ts, NULL);

	uint64_t start = 0;
	rrt_client_t c;
	rr_net_server_hello_t h;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);
	CHECK(open_client(&c, port, "client") == 0 && send_hello(&c, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_hello(&c, &h) == 0);

	uint64_t ms = elapsed_ms(start);

	rrt_client_close(&c);

	for (size_t i = 0; i < STALLED; i++) {
		close(stall[i]);
	}

	rr_net_peers_stop(p);
	CHECK(ms < rrt_ms(1000u));
	return 0;
}

/*
 * When every handshake place is in use, the listener rests without spinning while a connection
 * waits in the backlog, and the next client waits until a place frees; it is not reset.
 */
static int test_handshakes_full(void)
{
	rr_net_client_hooks_t hooks = {
	    .handle = handle, .max_connections = 1, .max_message_bytes = 1u << 20};
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;
	int stall[2u + RR_NET_LINKS_MAX]; /* every place, and one more for the backlog */
	struct timespec ts = {0, 300 * 1000000L};

	CHECK(start_timed(&hooks, 3000u, &p, &port) == 0);

	for (size_t i = 0; i < sizeof(stall) / sizeof(stall[0]); i++) {
		stall[i] = rrt_raw_stall(port);
		CHECK(stall[i] >= 0);
	}

	nanosleep(&ts, NULL);

	uint64_t user0 = 0;
	uint64_t sys0 = 0;
	uint64_t user1 = 0;
	uint64_t sys1 = 0;
	struct timespec idle = {1, 0};

	CHECK(rr_clock_cpu_us(&user0, &sys0) == RR_OK);
	nanosleep(&idle, NULL);
	CHECK(rr_clock_cpu_us(&user1, &sys1) == RR_OK);
	CHECK((user1 - user0) + (sys1 - sys0) < 300000u);

	uint64_t start = 0;
	rrt_client_t c;
	rr_net_server_hello_t h;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);
	CHECK(open_client(&c, port, "client") == 0 && send_hello(&c, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_hello(&c, &h) == 0);

	uint64_t ms = elapsed_ms(start);

	rrt_client_close(&c);

	for (size_t i = 0; i < sizeof(stall) / sizeof(stall[0]); i++) {
		close(stall[i]);
	}

	rr_net_peers_stop(p);
	CHECK(ms >= 500u);
	return 0;
}

#define WAVE_STALLS 96u /* three times the handshakes that may want CPU at once */

/*
 * Stalled connections are taken from the listen queue in waves, not all at once: their
 * deadlines start, and so end, at different times. All at once would let a burst miss them.
 */
static int test_fresh_waves(void)
{
	rr_net_client_hooks_t hooks = {
	    .handle = handle, .max_connections = 2u * WAVE_STALLS, .max_message_bytes = 1u << 20};
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;
	struct pollfd fds[WAVE_STALLS];
	uint64_t closed_ms[WAVE_STALLS];
	uint64_t start = 0;

	CHECK(start_timed(&hooks, 500u, &p, &port) == 0);
	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	for (size_t i = 0; i < WAVE_STALLS; i++) {
		fds[i].fd = rrt_raw_stall(port);
		fds[i].events = POLLIN;
		closed_ms[i] = 0;
		CHECK(fds[i].fd >= 0);
	}

	size_t open = WAVE_STALLS;

	while (open > 0 && elapsed_ms(start) < rrt_ms(10000u)) {
		CHECK(poll(fds, WAVE_STALLS, 100) >= 0);

		for (size_t i = 0; i < WAVE_STALLS; i++) {
			if (fds[i].fd >= 0 && fds[i].revents != 0) {
				closed_ms[i] = elapsed_ms(start);
				close(fds[i].fd);
				fds[i].fd = -1;
				open--;
			}
		}
	}

	rr_net_peers_stop(p);
	CHECK(open == 0);

	uint64_t first = UINT64_MAX;
	uint64_t last = 0;

	for (size_t i = 0; i < WAVE_STALLS; i++) {
		first = closed_ms[i] < first ? closed_ms[i] : first;
		last = closed_ms[i] > last ? closed_ms[i] : last;
	}

	CHECK(last - first >= 150u);
	return 0;
}

#define BURST 128u

typedef struct burst_client {
	uint16_t port;
	bool ok;
	rrt_client_t c;
	bool open;
	rr_thread_t thread;
} burst_client_t;

static void *burst_main(void *arg)
{
	burst_client_t *b = arg;
	rr_net_server_hello_t h;

	b->open = open_client(&b->c, b->port, "client") == 0;
	b->ok =
	    b->open && send_hello(&b->c, RR_NET_CLIENT_VERSION) == 0 && expect_hello(&b->c, &h) == 0;
	return NULL;
}

/*
 * A burst of clients that connect at once, at the default handshake_timeout: each is served,
 * none is refused. The clients share the CPU with the server, so a short limit would fail them.
 */
static int test_handshake_burst(void)
{
	rr_net_client_hooks_t hooks = {
	    .handle = handle, .max_connections = BURST, .max_message_bytes = 1u << 20};
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;
	uint64_t limit = 0;
	static burst_client_t b[BURST];

	CHECK(rr_fd_limit_raise(&limit) == RR_OK && limit >= 4u * BURST);
	CHECK(start_timed(&hooks, 1000u, &p, &port) == 0);

	for (size_t i = 0; i < BURST; i++) {
		memset(&b[i], 0, sizeof(b[i]));
		b[i].port = port;
		CHECK(rr_thread_create(&b[i].thread, burst_main, &b[i]) == RR_OK);
	}

	unsigned ok = 0;

	for (size_t i = 0; i < BURST; i++) {
		CHECK(rr_thread_join(&b[i].thread, NULL) == RR_OK);
		ok += b[i].ok ? 1u : 0u;
	}

	for (size_t i = 0; i < BURST; i++) {
		if (b[i].open) {
			rrt_client_close(&b[i].c);
		}
	}

	rr_net_peers_stop(p);

	if (ok != BURST) {
		fprintf(stderr, "burst: %u of %u clients got their hello\n", ok, BURST);
	}

	CHECK(ok == BURST);
	return 0;
}

#define PENDING_CONNS 4u

/* The pending requests by request id, 1 to PENDING_CONNS: handle_later stores them. */
static rr_net_client_req_t *_Atomic pending[PENDING_CONNS + 1u];
static _Atomic unsigned completed;
static _Atomic unsigned closed_count;
static _Atomic unsigned closed_early; /* sessions that closed before their request was complete */

static void closed_later(void)
{
	if (atomic_load(&completed) == 0) {
		atomic_fetch_add(&closed_early, 1u);
	}

	atomic_fetch_add(&closed_count, 1u);
}

/* Leaves every TOPIC_CREATE pending for the test thread to complete. */
static int handle_later(void *ctx, uint64_t session_id, const char *principal,
                        rr_net_client_req_t *req)
{
	uint32_t rid = req->len >= 4 ? rr_get_le32(req->body) : 0;
	uintptr_t at = (uintptr_t) req->server;

	(void) ctx;
	(void) session_id;
	(void) principal;

	if (req->kind == RR_NET_CLIENT_REQ_CLOSED) {
		closed_later();
		return RR_NET_CLIENT_DONE;
	}

	if (rid == 0 || rid > PENDING_CONNS || req->server == NULL || at % _Alignof(max_align_t) != 0) {
		return RR_NET_CLIENT_DONE;
	}

	atomic_store(&pending[rid], req);
	return RR_NET_CLIENT_PENDING;
}

/* Wait until handle_later holds request rid. */
static int await_pending(uint32_t rid)
{
	struct timespec ts = {0, 5 * 1000000L};

	for (unsigned i = 0; i < rrt_ms(5000u) / 5u && atomic_load(&pending[rid]) == NULL; i++) {
		nanosleep(&ts, NULL);
	}

	CHECK(atomic_load(&pending[rid]) != NULL);
	return 0;
}

static void complete_pending(uint32_t rid)
{
	rr_net_client_req_t *req = atomic_exchange(&pending[rid], NULL);

	answer_create(req);
	atomic_fetch_add(&completed, 1u);
	rr_net_client_complete(req);
}

/*
 * Requests on several connections wait at once and are completed out of order from another thread:
 * each connection gets its own answer.
 */
static int test_pending_requests(void)
{
	rr_net_client_hooks_t hooks = {.handle = handle_later,
	                               .asks = RR_NET_CLIENT_ASK_CLOSED,
	                               .max_connections = PENDING_CONNS,
	                               .max_message_bytes = 1u << 20,
	                               .req_bytes = 24};
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;
	rrt_client_t c[PENDING_CONNS];
	rr_net_server_hello_t h;

	CHECK(start(&hooks, &p, &port) == 0);

	for (uint32_t i = 0; i < PENDING_CONNS; i++) {
		CHECK(open_client(&c[i], port, "client") == 0);
		CHECK(send_hello(&c[i], RR_NET_CLIENT_VERSION) == 0 && expect_hello(&c[i], &h) == 0);
		CHECK(rrt_client_set_timeout(&c[i], 5) == 0);
		CHECK(send_topic_create(&c[i], i + 1u) == 0);
	}

	for (uint32_t i = PENDING_CONNS; i > 0; i--) {
		CHECK(await_pending(i) == 0);
		complete_pending(i);
	}

	for (uint32_t i = 0; i < PENDING_CONNS; i++) {
		uint8_t type = 0;
		uint8_t body[64];
		size_t len = 0;

		CHECK(rrt_client_recv_frame(&c[i], &type, body, sizeof(body), &len) == 0);
		CHECK(type == RR_NET_FRAME_TOPIC_CREATE_OK && len >= 4 && rr_get_le32(body) == i + 1u);
	}

	/* The connection still serves: a second request waits and is answered too. */
	CHECK(send_topic_create(&c[0], 1) == 0 && await_pending(1) == 0);
	complete_pending(1);

	uint8_t type = 0;
	uint8_t body[64];
	size_t len = 0;

	CHECK(rrt_client_recv_frame(&c[0], &type, body, sizeof(body), &len) == 0);
	CHECK(type == RR_NET_FRAME_TOPIC_CREATE_OK && rr_get_le32(body) == 1u);

	for (uint32_t i = 0; i < PENDING_CONNS; i++) {
		rrt_client_close(&c[i]);
	}

	rr_net_peers_stop(p);
	return 0;
}

/* A client that leaves while its request waits: the session ends only after the completion. */
static int test_close_while_pending(void)
{
	rr_net_client_hooks_t hooks = {.handle = handle_later,
	                               .asks = RR_NET_CLIENT_ASK_CLOSED,
	                               .max_connections = 1,
	                               .max_message_bytes = 1u << 20,
	                               .req_bytes = 8};
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;
	rrt_client_t c;
	rr_net_server_hello_t h;
	struct timespec ts = {0, 5 * 1000000L};

	atomic_store(&completed, 0u);
	atomic_store(&closed_count, 0u);
	atomic_store(&closed_early, 0u);
	CHECK(start(&hooks, &p, &port) == 0);
	CHECK(open_client(&c, port, "client") == 0);
	CHECK(send_hello(&c, RR_NET_CLIENT_VERSION) == 0 && expect_hello(&c, &h) == 0);
	CHECK(send_topic_create(&c, 2) == 0 && await_pending(2) == 0);
	rrt_client_close(&c);

	/* Give the connection time to see the close before the completion comes. */
	for (unsigned i = 0; i < 40u; i++) {
		nanosleep(&ts, NULL);
	}

	CHECK(atomic_load(&closed_count) == 0u);
	complete_pending(2);

	for (unsigned i = 0; i < rrt_ms(5000u) / 5u && atomic_load(&closed_count) == 0u; i++) {
		nanosleep(&ts, NULL);
	}

	CHECK(atomic_load(&closed_count) == 1u && atomic_load(&closed_early) == 0u);
	rr_net_peers_stop(p);
	return 0;
}

/* Requests 50, 51 and 52 of the feed tests: 50 opens a feed, 51 waits, 52 is answered at once. */
#define RID_FEED 50u
#define RID_HELD 51u
#define RID_NOW 52u
#define RID_KEY1 53u /* opens the feed of key 1 */
#define RID_KEY2 54u /* opens the feed of key 2 */
#define RID_PUSH 777u

static uint8_t push_frame[RR_NET_FRAME_HEADER_BYTES + (64u << 10)];
static size_t push_len;
static _Atomic unsigned push_ready; /* frames the feed may still give */
static _Atomic bool push_forever;   /* the feed always has a frame */
static _Atomic unsigned feeds_released;
static rr_net_client_req_t *_Atomic held;
static int feed_token;
static int key_tokens[2];             /* the feeds of keys 1 and 2 */
static _Atomic unsigned key_ready[2]; /* frames each may still give */
static _Atomic unsigned key_pulls[2]; /* times each was asked for a frame */

static int handle_feed(void *ctx, uint64_t session_id, const char *principal,
                       rr_net_client_req_t *req)
{
	(void) ctx;
	(void) session_id;
	(void) principal;

	if (req->kind == RR_NET_CLIENT_REQ_CLOSED) {
		atomic_fetch_add(&closed_count, 1u);
		return RR_NET_CLIENT_DONE;
	}

	uint32_t rid = req->len >= 4 ? rr_get_le32(req->body) : 0;

	if (rid == RID_HELD) {
		atomic_store(&held, req);
		return RR_NET_CLIENT_PENDING;
	}

	answer_create(req);

	if (rid == RID_FEED) {
		req->reply.feed = &feed_token;
	} else if (rid == RID_KEY1 || rid == RID_KEY2) {
		req->reply.feed = &key_tokens[rid - RID_KEY1];
		req->reply.feed_key = rid - RID_KEY1 + 1u;
	}

	return RR_NET_CLIENT_DONE;
}

static bool feed_next_test(void *ctx, void *feed, const uint8_t **frame, size_t *len)
{
	(void) ctx;

	if (feed == &key_tokens[0] || feed == &key_tokens[1]) {
		size_t k = feed == &key_tokens[0] ? 0u : 1u;
		unsigned n = atomic_load(&key_ready[k]);

		atomic_fetch_add(&key_pulls[k], 1u);

		if (n == 0 || !atomic_compare_exchange_strong(&key_ready[k], &n, n - 1u)) {
			return false;
		}

		*frame = push_frame;
		*len = push_len;
		return true;
	}

	if (!atomic_load(&push_forever)) {
		unsigned n = atomic_load(&push_ready);

		if (n == 0 || !atomic_compare_exchange_strong(&push_ready, &n, n - 1u)) {
			return false;
		}
	}

	*frame = push_frame;
	*len = push_len;
	return true;
}

static void feed_release_test(void *ctx, void *feed)
{
	(void) ctx;
	(void) feed;
	atomic_fetch_add(&feeds_released, 1u);
}

/* A push frame: a TOPIC_CREATE_OK for RID_PUSH, padded to body bytes. */
static void make_push(size_t body)
{
	uint8_t b[64u << 10];

	memset(b, 0, sizeof(b));
	rr_put_le32(b, RID_PUSH);
	push_len = rr_net_client_frame_build(push_frame, RR_NET_FRAME_TOPIC_CREATE_OK, b, body);
}

static int expect_create_ok(rrt_client_t *c, uint32_t rid)
{
	uint8_t type = 0;
	uint8_t body[256];
	size_t len = 0;

	CHECK(rrt_client_recv_frame(c, &type, body, sizeof(body), &len) == 0);
	CHECK(type == RR_NET_FRAME_TOPIC_CREATE_OK && len >= 4 && rr_get_le32(body) == rid);
	return 0;
}

/* A client that speaks a newer version is answered with the highest this node speaks. */
static int test_newer_client_steps_down(uint16_t port)
{
	static const uint16_t asked[] = {RR_NET_CLIENT_VERSION + 1u, 0xFFFFu};

	for (size_t i = 0; i < sizeof(asked) / sizeof(asked[0]); i++) {
		rrt_client_t c;
		rr_net_server_hello_t h;

		CHECK(open_client(&c, port, "client") == 0);
		CHECK(send_hello(&c, asked[i]) == 0);
		CHECK(expect_hello(&c, &h) == 0);
		CHECK(h.version == RR_NET_CLIENT_VERSION && h.flags == 0 && h.last_version == 0);
		CHECK(send_topic_create(&c, 77) == 0);
		CHECK(expect_create_ok(&c, 77) == 0);
		rrt_client_close(&c);
	}

	return 0;
}

static int await_count(_Atomic unsigned *v, unsigned want, unsigned ms)
{
	struct timespec ts = {0, 5 * 1000000L};

	for (unsigned i = 0; i < rrt_ms(ms) / 5u && atomic_load(v) < want; i++) {
		nanosleep(&ts, NULL);
	}

	CHECK(atomic_load(v) >= want);
	return 0;
}

/* More connections than loops: each one is answered, in any order of sending. */
static int test_more_connections_than_loops(void)
{
	enum { CONNS = 16 };
	rr_net_client_hooks_t hooks = {
	    .handle = handle, .max_connections = CONNS, .max_message_bytes = 1u << 20, .threads = 2};
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;
	rrt_client_t c[CONNS];
	rr_net_server_hello_t h;

	CHECK(start(&hooks, &p, &port) == 0);

	for (uint32_t i = 0; i < CONNS; i++) {
		CHECK(open_client(&c[i], port, "client") == 0);
		CHECK(send_hello(&c[i], RR_NET_CLIENT_VERSION) == 0 && expect_hello(&c[i], &h) == 0);
		CHECK(rrt_client_set_timeout(&c[i], 5) == 0);
	}

	for (uint32_t i = CONNS; i > 0; i--) {
		CHECK(send_topic_create(&c[i - 1u], i) == 0);
	}

	for (uint32_t i = 0; i < CONNS; i++) {
		CHECK(expect_create_ok(&c[i], i + 1u) == 0);
		rrt_client_close(&c[i]);
	}

	rr_net_peers_stop(p);
	return 0;
}

/*
 * Rule A: while a request waits, its connection takes no frame from its feeds, so the reply goes
 * out before any frame that the request may have caused.
 */
static int test_reply_before_feed(void)
{
	rr_net_client_hooks_t hooks = {.handle = handle_feed,
	                               .feed_next = feed_next_test,
	                               .feed_release = feed_release_test,
	                               .asks = RR_NET_CLIENT_ASK_CLOSED,
	                               .max_connections = 2,
	                               .max_message_bytes = 1u << 20};
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;
	rrt_client_t c;
	rr_net_server_hello_t h;
	struct timespec ts = {0, 5 * 1000000L};

	make_push(8);
	atomic_store(&push_ready, 0u);
	atomic_store(&push_forever, false);
	atomic_store(&held, NULL);
	CHECK(start(&hooks, &p, &port) == 0);
	CHECK(open_client(&c, port, "client") == 0 && rrt_client_set_timeout(&c, 5) == 0);
	CHECK(send_hello(&c, RR_NET_CLIENT_VERSION) == 0 && expect_hello(&c, &h) == 0);
	CHECK(send_topic_create(&c, RID_FEED) == 0 && expect_create_ok(&c, RID_FEED) == 0);
	CHECK(send_topic_create(&c, RID_HELD) == 0);

	for (unsigned i = 0; i < rrt_ms(5000u) / 5u && atomic_load(&held) == NULL; i++) {
		nanosleep(&ts, NULL);
	}

	CHECK(atomic_load(&held) != NULL);

	/* The feed has a frame now. Several sweeps pass while the request still waits. */
	atomic_store(&push_ready, 1u);

	for (unsigned i = 0; i < 60u; i++) {
		nanosleep(&ts, NULL);
	}

	CHECK(atomic_load(&push_ready) == 1u);

	rr_net_client_req_t *req = atomic_exchange(&held, NULL);

	answer_create(req);
	rr_net_client_complete(req);
	CHECK(expect_create_ok(&c, RID_HELD) == 0);
	CHECK(expect_create_ok(&c, RID_PUSH) == 0);
	rrt_client_close(&c);
	rr_net_peers_stop(p);
	return 0;
}

/*
 * A client that stops reading fills its send queue: the node stops pulling its feed, closes it once
 * nothing went out for send_stall_ms, and another client on the same loop is answered meanwhile.
 */
static int test_slow_reader(void)
{
	rr_net_client_hooks_t hooks = {.handle = handle_feed,
	                               .feed_next = feed_next_test,
	                               .feed_release = feed_release_test,
	                               .asks = RR_NET_CLIENT_ASK_CLOSED,
	                               .max_connections = 2,
	                               .max_message_bytes = 1u << 20,
	                               .send_buffer_bytes = 128u << 10,
	                               .send_stall_ms = 500,
	                               .threads = 1};
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;
	rrt_client_t slow;
	rrt_client_t other;
	rr_net_server_hello_t h;

	make_push(64u << 10);
	atomic_store(&push_forever, false);
	atomic_store(&closed_count, 0u);
	atomic_store(&feeds_released, 0u);
	CHECK(start(&hooks, &p, &port) == 0);
	CHECK(open_client(&slow, port, "client") == 0 && rrt_client_set_timeout(&slow, 5) == 0);
	CHECK(open_client(&other, port, "client") == 0 && rrt_client_set_timeout(&other, 5) == 0);
	CHECK(send_hello(&slow, RR_NET_CLIENT_VERSION) == 0 && expect_hello(&slow, &h) == 0);
	CHECK(send_hello(&other, RR_NET_CLIENT_VERSION) == 0 && expect_hello(&other, &h) == 0);
	CHECK(send_topic_create(&slow, RID_FEED) == 0 && expect_create_ok(&slow, RID_FEED) == 0);

	/* From here the slow client reads nothing while its feed never runs dry. */
	atomic_store(&push_forever, true);
	rr_net_peers_wake_clients(p, 0);

	for (uint32_t i = 0; i < 5u; i++) {
		CHECK(send_topic_create(&other, RID_NOW) == 0 && expect_create_ok(&other, RID_NOW) == 0);
	}

	CHECK(await_count(&closed_count, 1u, 5000u) == 0);
	CHECK(atomic_load(&feeds_released) == 1u);
	CHECK(send_topic_create(&other, RID_NOW) == 0 && expect_create_ok(&other, RID_NOW) == 0);
	atomic_store(&push_forever, false);
	rrt_client_close(&slow);
	rrt_client_close(&other);
	rr_net_peers_stop(p);
	return 0;
}

/*
 * A wake names a feed key: only the connections with a feed of that key are asked for frames. A
 * feed that has a frame but is not woken is not asked: there is no poll.
 */
static int test_feed_keys(void)
{
	rr_net_client_hooks_t hooks = {.handle = handle_feed,
	                               .feed_next = feed_next_test,
	                               .feed_release = feed_release_test,
	                               .asks = RR_NET_CLIENT_ASK_CLOSED,
	                               .max_connections = 2,
	                               .max_message_bytes = 1u << 20,
	                               .threads = 1};
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;
	rrt_client_t c[2];
	rr_net_server_hello_t h;
	struct timespec ts = {0, 300 * 1000000L};

	make_push(8);
	CHECK(start(&hooks, &p, &port) == 0);

	for (uint32_t i = 0; i < 2u; i++) {
		atomic_store(&key_ready[i], 0u);
		CHECK(open_client(&c[i], port, "client") == 0 && rrt_client_set_timeout(&c[i], 5) == 0);
		CHECK(send_hello(&c[i], RR_NET_CLIENT_VERSION) == 0 && expect_hello(&c[i], &h) == 0);
		CHECK(send_topic_create(&c[i], RID_KEY1 + i) == 0);
		CHECK(expect_create_ok(&c[i], RID_KEY1 + i) == 0);
	}

	/* Each feed was asked once at its attach, and had nothing. */
	CHECK(await_count(&key_pulls[0], 1u, 5000u) == 0 && await_count(&key_pulls[1], 1u, 5000u) == 0);
	nanosleep(&ts, NULL);

	unsigned before1 = atomic_load(&key_pulls[0]);

	/* Key 2 moved: its connection gets the frame, the feed of key 1 is not asked. */
	atomic_store(&key_ready[1], 1u);
	rr_net_peers_wake_clients(p, 2u);
	CHECK(expect_create_ok(&c[1], RID_PUSH) == 0);
	rr_net_peers_wake_clients(p, 3u); /* no feed has key 3 */
	nanosleep(&ts, NULL);
	CHECK(atomic_load(&key_pulls[0]) == before1);

	/* Key 1 has a frame but no wake: longer than any sweep, nobody asks for it. */
	atomic_store(&key_ready[0], 1u);
	nanosleep(&ts, NULL);
	CHECK(atomic_load(&key_pulls[0]) == before1 && atomic_load(&key_ready[0]) == 1u);
	rr_net_peers_wake_clients(p, 1u);
	CHECK(expect_create_ok(&c[0], RID_PUSH) == 0);

	rrt_client_close(&c[0]);
	rrt_client_close(&c[1]);
	rr_net_peers_stop(p);
	return 0;
}

/* Three feeds of one key on one connection. Requests 700 to 702 open them, frames carry 710 up. */
#define RID_TURN 700u
#define RID_TURN_PUSH 710u
#define TURN_FEEDS 3u
#define TURN_BACKLOG 200u

static uint8_t turn_frames[TURN_FEEDS][RR_NET_FRAME_HEADER_BYTES + 8u];
static size_t turn_frame_len;
static _Atomic unsigned turn_ready[TURN_FEEDS]; /* frames each may still give */

static int handle_turns(void *ctx, uint64_t session_id, const char *principal,
                        rr_net_client_req_t *req)
{
	(void) ctx;
	(void) session_id;
	(void) principal;

	uint32_t rid = req->len >= 4 ? rr_get_le32(req->body) : 0;

	answer_create(req);

	if (rid >= RID_TURN && rid < RID_TURN + TURN_FEEDS) {
		req->reply.feed = &turn_ready[rid - RID_TURN];
		req->reply.feed_key = 1u;
	}

	return RR_NET_CLIENT_DONE;
}

static bool feed_next_turns(void *ctx, void *feed, const uint8_t **frame, size_t *len)
{
	(void) ctx;

	size_t i = (size_t) ((_Atomic unsigned *) feed - turn_ready);
	unsigned n = atomic_load(&turn_ready[i]);

	if (n == 0) {
		return false;
	}

	atomic_store(&turn_ready[i], n - 1u);
	*frame = turn_frames[i];
	*len = turn_frame_len;
	return true;
}

/* Feed at has one frame, the others a backlog. *ahead: the backlog frames that went before it. */
static int frames_ahead_of(uint16_t port, rr_net_peers_t *p, uint32_t at, unsigned *ahead)
{
	rrt_client_t c;
	rr_net_server_hello_t h;
	struct timespec ts = {0, 300 * 1000000L};
	unsigned total = (TURN_FEEDS - 1u) * TURN_BACKLOG + 1u;
	bool seen = false;

	CHECK(open_client(&c, port, "client") == 0 && rrt_client_set_timeout(&c, 5) == 0);
	CHECK(send_hello(&c, RR_NET_CLIENT_VERSION) == 0 && expect_hello(&c, &h) == 0);

	for (uint32_t i = 0; i < TURN_FEEDS; i++) {
		CHECK(send_topic_create(&c, RID_TURN + i) == 0);
		CHECK(expect_create_ok(&c, RID_TURN + i) == 0);
	}

	/* The pull after the last attach is over: from here only the wake asks the feeds. */
	nanosleep(&ts, NULL);

	for (uint32_t i = 0; i < TURN_FEEDS; i++) {
		atomic_store(&turn_ready[i], i == at ? 1u : TURN_BACKLOG);
	}

	rr_net_peers_wake_clients(p, 1u);
	*ahead = 0;

	for (unsigned n = 0; n < total; n++) {
		uint8_t type = 0;
		uint8_t body[64];
		size_t len = 0;

		CHECK(rrt_client_recv_frame(&c, &type, body, sizeof(body), &len) == 0 && len >= 4);
		seen = seen || rr_get_le32(body) == RID_TURN_PUSH + at;
		*ahead += seen ? 0u : 1u;
	}

	rrt_client_close(&c);
	CHECK(seen);
	return 0;
}

/* The feeds of one connection take turns: a backlog on two of them does not starve the third. */
static int test_feeds_take_turns(void)
{
	static const uint32_t order[TURN_FEEDS] = {0, 2, 1};
	rr_net_client_hooks_t hooks = {.handle = handle_turns,
	                               .feed_next = feed_next_turns,
	                               .feed_release = feed_release_test,
	                               .max_connections = 2,
	                               .max_message_bytes = 1u << 20,
	                               .threads = 1};
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;
	unsigned ahead[TURN_FEEDS] = {0};

	for (uint32_t i = 0; i < TURN_FEEDS; i++) {
		uint8_t b[8] = {0};

		rr_put_le32(b, RID_TURN_PUSH + i);
		turn_frame_len =
		    rr_net_client_frame_build(turn_frames[i], RR_NET_FRAME_TOPIC_CREATE_OK, b, sizeof(b));
	}

	CHECK(start(&hooks, &p, &port) == 0);

	for (size_t i = 0; i < TURN_FEEDS; i++) {
		CHECK(frames_ahead_of(port, p, order[i], &ahead[order[i]]) == 0);
	}

	rr_net_peers_stop(p);
	fprintf(stderr, "backlog frames sent before the one of feed 0, 1, 2: %u, %u, %u\n", ahead[0],
	        ahead[1], ahead[2]);

	/* A fair turn is 2 frames at most. */
	CHECK(ahead[0] <= 10u && ahead[2] <= 10u);
	CHECK(ahead[1] <= 10u);
	return 0;
}

/* Request 800 + k opens a feed of key k at once, 850 + k when the test completes it. */
#define RID_GROW_NOW 800u
#define RID_GROW_LATER 850u
#define RID_GROW_BLOCK 899u /* its handler holds the loop thread until the test lets go */
#define GROW_KEYS 5u

static _Atomic unsigned grow_ready[GROW_KEYS + 1u]; /* the feeds by key: frames each may give */
static rr_net_client_req_t *_Atomic grow_held;
static _Atomic unsigned grow_blocked;
static _Atomic bool grow_go;

static void answer_grow(rr_net_client_req_t *req, uint32_t key)
{
	answer_create(req);
	req->reply.feed = &grow_ready[key];
	req->reply.feed_key = key;
}

static int handle_grow(void *ctx, uint64_t session_id, const char *principal,
                       rr_net_client_req_t *req)
{
	struct timespec ts = {0, 1000000L};
	uint32_t rid = req->len >= 4 ? rr_get_le32(req->body) : 0;

	(void) ctx;
	(void) session_id;
	(void) principal;

	if (rid > RID_GROW_LATER && rid <= RID_GROW_LATER + GROW_KEYS) {
		atomic_store(&grow_held, req);
		return RR_NET_CLIENT_PENDING;
	}

	if (rid == RID_GROW_BLOCK) {
		atomic_store(&grow_blocked, 1u);

		while (!atomic_load(&grow_go)) {
			nanosleep(&ts, NULL);
		}
	}

	if (rid > RID_GROW_NOW && rid <= RID_GROW_NOW + GROW_KEYS) {
		answer_grow(req, rid - RID_GROW_NOW);
	} else {
		answer_create(req);
	}

	return RR_NET_CLIENT_DONE;
}

static bool feed_next_grow(void *ctx, void *feed, const uint8_t **frame, size_t *len)
{
	_Atomic unsigned *ready = feed;
	unsigned n = atomic_load(ready);

	(void) ctx;

	if (n == 0) {
		return false;
	}

	atomic_store(ready, n - 1u);
	*frame = push_frame;
	*len = push_len;
	return true;
}

/*
 * In one pass of the loop, key 3 is woken and a request that opens a feed of key completes. *got:
 * the consumer of key 3 receives its frame.
 */
static int wake_beside_attach(rr_net_peers_t *p, rrt_client_t *owner, rrt_client_t *blocker,
                              rrt_client_t *consumer, uint32_t key, bool *got)
{
	struct timespec ts = {0, 5 * 1000000L};
	uint8_t type = 0;
	uint8_t body[64];
	size_t len = 0;

	atomic_store(&grow_held, NULL);
	atomic_store(&grow_blocked, 0u);
	atomic_store(&grow_go, false);
	CHECK(send_topic_create(owner, RID_GROW_LATER + key) == 0);

	for (unsigned i = 0; i < rrt_ms(5000u) / 5u && atomic_load(&grow_held) == NULL; i++) {
		nanosleep(&ts, NULL);
	}

	rr_net_client_req_t *req = atomic_load(&grow_held);

	CHECK(req != NULL);
	CHECK(send_topic_create(blocker, RID_GROW_BLOCK) == 0);
	CHECK(await_count(&grow_blocked, 1u, 5000u) == 0);

	/* The loop thread is held: it takes the wake and the completion together. */
	atomic_store(&grow_ready[3], 1u);
	rr_net_peers_wake_clients(p, 3u);
	answer_grow(req, key);
	rr_net_client_complete(req);
	atomic_store(&grow_go, true);
	CHECK(expect_create_ok(blocker, RID_GROW_BLOCK) == 0);
	CHECK(expect_create_ok(owner, RID_GROW_LATER + key) == 0);
	*got = rrt_client_recv_frame(consumer, &type, body, sizeof(body), &len) == 0;
	CHECK(*got || consumer->recv_why == RRT_RECV_TIMEOUT);
	CHECK(!*got || (len >= 4 && rr_get_le32(body) == RID_PUSH));
	return 0;
}

/* A wake of a feed key reaches its feeds when the same pass attaches a feed of a new key. */
static int test_wake_while_keys_grow(void)
{
	rr_net_client_hooks_t hooks = {.handle = handle_grow,
	                               .feed_next = feed_next_grow,
	                               .feed_release = feed_release_test,
	                               .max_connections = 3,
	                               .max_message_bytes = 1u << 20,
	                               .threads = 1};
	static const uint32_t owned[] = {1, 2, 4};
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;
	rrt_client_t c[3]; /* the owner of the other keys, the blocker, the consumer of key 3 */
	rr_net_server_hello_t h;
	struct timespec ts = {0, 300 * 1000000L};
	bool known = false;
	bool grown = false;

	make_push(8);
	CHECK(start(&hooks, &p, &port) == 0);

	for (size_t i = 0; i < 3u; i++) {
		CHECK(open_client(&c[i], port, "client") == 0 && rrt_client_set_timeout(&c[i], 2) == 0);
		CHECK(send_hello(&c[i], RR_NET_CLIENT_VERSION) == 0 && expect_hello(&c[i], &h) == 0);
	}

	for (size_t i = 0; i < 3u; i++) {
		CHECK(send_topic_create(&c[0], RID_GROW_NOW + owned[i]) == 0);
		CHECK(expect_create_ok(&c[0], RID_GROW_NOW + owned[i]) == 0);
	}

	CHECK(send_topic_create(&c[2], RID_GROW_NOW + 3u) == 0);
	CHECK(expect_create_ok(&c[2], RID_GROW_NOW + 3u) == 0);
	nanosleep(&ts, NULL);

	/* A second feed of key 4 needs no new entry. Key 5 is the fifth: the table of four grows. */
	CHECK(wake_beside_attach(p, &c[0], &c[1], &c[2], 4u, &known) == 0);
	CHECK(known);
	CHECK(wake_beside_attach(p, &c[0], &c[1], &c[2], 5u, &grown) == 0);

	unsigned left = atomic_load(&grow_ready[3]);

	/* The feed itself works: the next wake of its key brings the frame. */
	if (!grown) {
		rr_net_peers_wake_clients(p, 3u);
		CHECK(expect_create_ok(&c[2], RID_PUSH) == 0);
	}

	for (size_t i = 0; i < 3u; i++) {
		rrt_client_close(&c[i]);
	}

	rr_net_peers_stop(p);

	if (!grown) {
		fprintf(stderr, "key 3 was woken, its feed still held %u frame after 2 s\n", left);
	}

	CHECK(grown);
	return 0;
}

/* Request 900 + k opens feed k of key 1 on its connection. The frames of feed k carry 920 + k. */
#define RID_PLACE 900u
#define RID_PLACE_PUSH 920u
#define PLACE_FEEDS (RR_NET_CLIENT_FEEDS_MAX + 1u)

typedef struct place_feed {
	_Atomic unsigned ready; /* frames it may still give */
	_Atomic unsigned gave;  /* frames it gave */
	_Atomic unsigned released;
	_Atomic bool over;
	uint8_t frame[RR_NET_FRAME_HEADER_BYTES + 8u];
} place_feed_t;

static place_feed_t place_feeds[PLACE_FEEDS];
static size_t place_frame_len;
static _Atomic bool place_big; /* every frame is push_frame, and a ready feed never runs dry */
static rr_net_client_req_t *_Atomic place_held; /* place_big: the request past the last place */

static int handle_place(void *ctx, uint64_t session_id, const char *principal,
                        rr_net_client_req_t *req)
{
	(void) ctx;
	(void) session_id;
	(void) principal;

	if (req->kind == RR_NET_CLIENT_REQ_CLOSED) {
		atomic_fetch_add(&closed_count, 1u);
		return RR_NET_CLIENT_DONE;
	}

	uint32_t rid = req->len >= 4 ? rr_get_le32(req->body) : 0;

	if (rid == RID_PLACE + RR_NET_CLIENT_FEEDS_MAX && atomic_load(&place_big)) {
		atomic_store(&place_held, req);
		return RR_NET_CLIENT_PENDING;
	}

	answer_create(req);

	if (rid >= RID_PLACE && rid < RID_PLACE + PLACE_FEEDS) {
		req->reply.feed = &place_feeds[rid - RID_PLACE];
		req->reply.feed_key = 1u;
	}

	return RR_NET_CLIENT_DONE;
}

static bool pipelines_place(uint8_t type)
{
	(void) type;
	return true;
}

static bool feed_next_place(void *ctx, void *feed, const uint8_t **frame, size_t *len)
{
	place_feed_t *f = feed;
	unsigned n = atomic_load(&f->ready);
	bool big = atomic_load(&place_big);

	(void) ctx;

	if (n == 0 || atomic_load(&f->over)) {
		return false;
	}

	if (!big) {
		atomic_store(&f->ready, n - 1u);
	}

	atomic_fetch_add(&f->gave, 1u);
	*frame = big ? push_frame : f->frame;
	*len = big ? push_len : place_frame_len;
	return true;
}

static bool feed_over_place(void *ctx, void *feed)
{
	place_feed_t *f = feed;

	(void) ctx;
	return atomic_load(&f->over);
}

static void feed_release_place(void *ctx, void *feed)
{
	place_feed_t *f = feed;

	(void) ctx;
	atomic_fetch_add(&f->released, 1u);
}

static uint16_t place_port;

static unsigned places_released(void)
{
	unsigned n = 0;

	for (size_t i = 0; i < PLACE_FEEDS; i++) {
		n += atomic_load(&place_feeds[i].released);
	}

	return n;
}

/* One connection with a feed in every place. */
static int fill_places(const rr_net_client_hooks_t *hooks, bool big, rr_net_peers_t **p,
                       rrt_client_t *c)
{
	rr_net_server_hello_t h;
	uint16_t port = 0;

	for (uint32_t i = 0; i < PLACE_FEEDS; i++) {
		uint8_t b[8] = {0};
		place_feed_t *f = &place_feeds[i];

		atomic_store(&f->ready, 0u);
		atomic_store(&f->gave, 0u);
		atomic_store(&f->released, 0u);
		atomic_store(&f->over, false);
		rr_put_le32(b, RID_PLACE_PUSH + i);
		place_frame_len =
		    rr_net_client_frame_build(f->frame, RR_NET_FRAME_TOPIC_CREATE_OK, b, sizeof(b));
	}

	make_push(64u << 10);
	atomic_store(&place_big, big);
	atomic_store(&closed_count, 0u);
	CHECK(start(hooks, p, &port) == 0);
	place_port = port;
	CHECK(open_client(c, port, "client") == 0 && rrt_client_set_timeout(c, 5) == 0);
	CHECK(send_hello(c, RR_NET_CLIENT_VERSION) == 0 && expect_hello(c, &h) == 0);

	for (uint32_t i = 0; i < RR_NET_CLIENT_FEEDS_MAX; i++) {
		CHECK(send_topic_create(c, RID_PLACE + i) == 0);
		CHECK(expect_create_ok(c, RID_PLACE + i) == 0);
	}

	return 0;
}

/* The connection refused its request with LIMIT, closed, and released every feed once. */
static int expect_no_place(rrt_client_t *c)
{
	uint8_t type = 0;
	uint8_t body[64];
	size_t len = 0;
	rr_net_error_t e;

	CHECK(rrt_client_recv_frame(c, &type, body, sizeof(body), &len) == 0);
	CHECK(type == RR_NET_FRAME_ERROR && rr_net_error_decode(body, len, &e) == RR_OK);
	CHECK(e.code == RR_NET_ERR_LIMIT && e.request_id == 0);
	CHECK(expect_closed(c) == 0);
	CHECK(await_count(&closed_count, 1u, 5000u) == 0);

	for (size_t i = 0; i < PLACE_FEEDS; i++) {
		CHECK(atomic_load(&place_feeds[i].released) == 1u);
	}

	return 0;
}

/* With every place taken, a new feed gets the place of one that is over and sent. */
static int test_feed_place_reused(void)
{
	rr_net_client_hooks_t hooks = {.handle = handle_place,
	                               .feed_next = feed_next_place,
	                               .feed_release = feed_release_place,
	                               .feed_over = feed_over_place,
	                               .asks = RR_NET_CLIENT_ASK_CLOSED,
	                               .max_connections = 2,
	                               .max_message_bytes = 1u << 20,
	                               .threads = 1};
	rr_net_peers_t *p = NULL;
	rrt_client_t c;

	CHECK(fill_places(&hooks, false, &p, &c) == 0);

	/* Feed 2 gives its last frame, which the client reads, and is over. */
	atomic_store(&place_feeds[2].ready, 1u);
	rr_net_peers_wake_clients(p, 1u);
	CHECK(expect_create_ok(&c, RID_PLACE_PUSH + 2u) == 0);
	atomic_store(&place_feeds[2].over, true);

	CHECK(send_topic_create(&c, RID_PLACE + RR_NET_CLIENT_FEEDS_MAX) == 0);
	CHECK(expect_create_ok(&c, RID_PLACE + RR_NET_CLIENT_FEEDS_MAX) == 0);
	CHECK(await_count(&place_feeds[2].released, 1u, 5000u) == 0 && places_released() == 1u);

	/* The new feed is reached by a wake of its key, and so is one that kept its place. */
	atomic_store(&place_feeds[RR_NET_CLIENT_FEEDS_MAX].ready, 1u);
	rr_net_peers_wake_clients(p, 1u);
	CHECK(expect_create_ok(&c, RID_PLACE_PUSH + RR_NET_CLIENT_FEEDS_MAX) == 0);
	atomic_store(&place_feeds[3].ready, 1u);
	rr_net_peers_wake_clients(p, 1u);
	CHECK(expect_create_ok(&c, RID_PLACE_PUSH + 3u) == 0);
	CHECK(atomic_load(&place_feeds[2].gave) == 1u);

	rrt_client_close(&c);
	CHECK(await_count(&closed_count, 1u, 5000u) == 0);

	for (size_t i = 0; i < PLACE_FEEDS; i++) {
		CHECK(atomic_load(&place_feeds[i].released) == 1u);
	}

	rr_net_peers_stop(p);
	return 0;
}

/* With every place taken by a live feed, a new feed is refused with LIMIT and a close. */
static int test_feed_no_place(void)
{
	rr_net_client_hooks_t hooks = {.handle = handle_place,
	                               .feed_next = feed_next_place,
	                               .feed_release = feed_release_place,
	                               .asks = RR_NET_CLIENT_ASK_CLOSED,
	                               .max_connections = 2,
	                               .max_message_bytes = 1u << 20,
	                               .threads = 1};
	rr_net_peers_t *p = NULL;
	rrt_client_t c;

	/* No feed_over hook: a feed is never over, whatever its own flag says. */
	CHECK(fill_places(&hooks, false, &p, &c) == 0);
	atomic_store(&place_feeds[2].over, true);
	CHECK(send_topic_create(&c, RID_PLACE + RR_NET_CLIENT_FEEDS_MAX) == 0);
	CHECK(expect_no_place(&c) == 0);
	rrt_client_close(&c);
	rr_net_peers_stop(p);
	return 0;
}

/* Two answers on connection c: its loop thread went round at least once in between. */
static int loop_turns(rrt_client_t *c)
{
	for (uint32_t i = 0; i < 2; i++) {
		CHECK(send_topic_create(c, 1u + i) == 0 && expect_create_ok(c, 1u + i) == 0);
	}

	return 0;
}

/* A feed that is over keeps its place while a frame of it still waits to be sent. */
static int test_feed_place_unsent(void)
{
	static uint8_t body[64u << 10];
	rr_net_client_hooks_t hooks = {.handle = handle_place,
	                               .feed_next = feed_next_place,
	                               .feed_release = feed_release_place,
	                               .feed_over = feed_over_place,
	                               .pipelines = pipelines_place,
	                               .asks = RR_NET_CLIENT_ASK_CLOSED,
	                               .max_connections = 2,
	                               .max_message_bytes = 1u << 20,
	                               .send_stall_ms = 60000,
	                               .threads = 1};
	struct timespec ts = {0, 500 * 1000000L};
	rr_net_peers_t *p = NULL;
	rrt_client_t c;
	rrt_client_t other;
	rr_net_server_hello_t h;
	unsigned gave = 0;
	bool stuck = false;

	atomic_store(&place_held, NULL);
	CHECK(fill_places(&hooks, true, &p, &c) == 0);
	CHECK(open_client(&other, place_port, "client") == 0);
	CHECK(rrt_client_set_timeout(&other, 5) == 0);
	CHECK(send_hello(&other, RR_NET_CLIENT_VERSION) == 0 && expect_hello(&other, &h) == 0);

	/*
	 * The request for one more feed waits in the server, where it stops no pull. The client reads
	 * nothing and sends nothing more: feed 0 gives frames until one waits behind a full socket.
	 * The answers on the other connection show that the loop thread ran and still gave none.
	 */
	CHECK(send_topic_create(&c, RID_PLACE + RR_NET_CLIENT_FEEDS_MAX) == 0);
	atomic_store(&place_feeds[0].ready, 1u);
	rr_net_peers_wake_clients(p, 1u);

	for (unsigned i = 0; i < 40u && !stuck; i++) {
		unsigned before = atomic_load(&place_feeds[0].gave);

		nanosleep(&ts, NULL);
		CHECK(loop_turns(&other) == 0);
		gave = atomic_load(&place_feeds[0].gave);
		stuck = gave > 0 && gave == before && atomic_load(&place_held) != NULL;
	}

	CHECK(stuck);

	rr_net_client_req_t *req = atomic_load(&place_held);

	/* Feed 0 is over with that frame unsent, and the request is answered with a feed. */
	atomic_store(&place_feeds[0].over, true);
	answer_create(req);
	req->reply.feed = &place_feeds[RR_NET_CLIENT_FEEDS_MAX];
	req->reply.feed_key = 1u;
	rr_net_client_complete(req);

	/* The server refuses the feed before the client reads: a read makes room for the frame. */
	CHECK(await_count(&place_feeds[RR_NET_CLIENT_FEEDS_MAX].released, 1u, 5000u) == 0);

	for (unsigned i = 0; i < gave; i++) {
		uint8_t type = 0;
		size_t len = 0;

		CHECK(rrt_client_recv_frame(&c, &type, body, sizeof(body), &len) == 0);
		CHECK(type == RR_NET_FRAME_TOPIC_CREATE_OK && len >= 4 && rr_get_le32(body) == RID_PUSH);
	}

	CHECK(expect_no_place(&c) == 0);
	CHECK(atomic_load(&place_feeds[0].gave) == gave);
	rrt_client_close(&c);
	rrt_client_close(&other);
	rr_net_peers_stop(p);
	return 0;
}

int main(void)
{
	rr_net_client_hooks_t hooks = {
	    .handle = handle, .max_connections = 8, .max_message_bytes = 1u << 20};
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;

	rr_log_set_level(RR_LOG_ERROR);

	if (rr_mutex_init(&principal_mu) != RR_OK || make_pki() != 0 || start(&hooks, &p, &port) != 0) {
		return 1;
	}

	int rc = test_handshake_and_request(port) || test_refusals(port) ||
	         test_intermediate_client(port) || test_newer_client_steps_down(port);

	rr_net_peers_stop(p);

	if (rc != 0 || test_connection_limit() != 0 || test_live_limits() != 0 ||
	    test_reserved_slots() != 0 || test_node_only_listener() != 0 ||
	    test_stop_with_clients() != 0 || test_separate_cas() != 0 ||
	    test_separate_cas_dial() != 0 || test_accept_hooks() != 0 || test_accept_reject() != 0 ||
	    test_accept_deadline() != 0 || test_stalled_handshake() != 0 ||
	    test_handshakes_full() != 0 || test_handshake_burst() != 0 || test_fresh_waves() != 0 ||
	    test_pending_requests() != 0 || test_close_while_pending() != 0 ||
	    test_more_connections_than_loops() != 0 || test_reply_before_feed() != 0 ||
	    test_slow_reader() != 0 || test_feed_keys() != 0 || test_feeds_take_turns() != 0 ||
	    test_wake_while_keys_grow() != 0 || test_feed_place_reused() != 0 ||
	    test_feed_no_place() != 0 || test_feed_place_unsent() != 0) {
		return 1;
	}

	rrt_ca_free(&ca);
	rrt_ca_free(&other_ca);
	puts("net_client: ok");
	return 0;
}
