#include <stdio.h>
#include <string.h>
#include <time.h>

#include "ratchet/abi/ext.h"
#include "ratchet/abi/rr_ext_hooks.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/format/cert_payload.h"
#include "ratchet/net/cert_capture.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/frame.h"
#include "ratchet/net/peers.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/dl.h"
#include "ratchet/platform/file.h"
#include "testclient.h"
#include "testpki.h"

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

static char last_principal[256];
static unsigned handled;

/* Answers every TOPIC_CREATE with an OK that repeats the request id. */
static void handle(void *ctx, uint64_t session_id, const char *principal, uint8_t type,
                   const uint8_t *body, size_t len, rr_net_client_reply_t *reply)
{
	rr_net_topic_create_ok_t ok = {0, 7, 9};

	(void) ctx;
	(void) session_id;
	handled++;
	snprintf(last_principal, sizeof(last_principal), "%s", principal);
	ok.request_id = len >= 4 && type == RR_NET_FRAME_TOPIC_CREATE ? rr_get_le32(body) : 0;
	rr_net_topic_create_ok_encode(&ok, reply->body);
	reply->type = RR_NET_FRAME_TOPIC_CREATE_OK;
	reply->len = RR_NET_TOPIC_CREATE_OK_BYTES;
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
	CHECK(strcmp(last_principal, PRINCIPAL) == 0);

	/* A second request on the same connection works. */
	CHECK(send_topic_create(&c, 4243) == 0);
	CHECK(rrt_client_recv_frame(&c, &type, body, sizeof(body), &len) == 0);
	CHECK(rr_net_topic_create_ok_decode(body, len, &ok) == RR_OK && ok.request_id == 4243);
	rrt_client_close(&c);
	return 0;
}

static int test_refusals(uint16_t port)
{
	rrt_client_t c;
	unsigned before = handled;
	uint8_t junk[RR_NET_FRAME_HEADER_BYTES];

	/* A newer protocol version gets an error code and a close. */
	CHECK(open_client(&c, port, "client") == 0);
	CHECK(send_hello(&c, 2) == 0);
	CHECK(expect_error(&c, RR_NET_ERR_BAD_REQUEST) == 0);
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
	if (open_client(&c, port, "rogue") == 0) {
		CHECK(send_hello(&c, RR_NET_CLIENT_VERSION) == 0);
		CHECK(expect_closed(&c) == 0);
		rrt_client_close(&c);
	}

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
	CHECK(strcmp(last_principal, principal) == 0);
	return 0;
}

/* The handshake fails, or the server closes the connection before any request. */
static int refused(uint16_t port, const char *name)
{
	rrt_client_t c;
	unsigned before = handled;

	if (open_client(&c, port, name) == 0) {
		CHECK(send_hello(&c, RR_NET_CLIENT_VERSION) == 0);
		CHECK(expect_closed(&c) == 0);
		rrt_client_close(&c);
	}

	CHECK(handled == before);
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

#define SEEN_MAX 64

/* The rows of every certificate sighting record taken from the listener. */
typedef struct seen_rows {
	rr_cert_row_t rows[SEEN_MAX];
	char names[SEEN_MAX][RR_CERT_NAME_MAX + 1];
	size_t count;
	size_t records;
} seen_rows_t;

static rr_status_t collect(void *ctx, const uint8_t *rec, size_t len)
{
	seen_rows_t *s = ctx;
	size_t at = 1;

	s->records++;

	for (uint8_t i = 0; i < rec[0]; i++) {
		size_t used = 0;

		if (s->count == SEEN_MAX ||
		    rr_cert_row_decode(rec + at, len - at, &s->rows[s->count], &used) != RR_OK) {
			return RR_ERR_CORRUPT;
		}

		rr_cert_row_t *r = &s->rows[s->count];

		memcpy(s->names[s->count], r->name, r->name_len);
		s->names[s->count][r->name_len] = '\0';
		r->name = s->names[s->count];
		s->count++;
		at += used;
	}

	return at == len ? RR_OK : RR_ERR_CORRUPT;
}

static rr_status_t collect_records(void *ctx, const uint8_t *rec, size_t len)
{
	seen_rows_t *s = ctx;

	RR_UNUSED(rec);
	RR_UNUSED(len);
	s->records++;
	return RR_OK;
}

static rr_status_t refuse_record(void *ctx, const uint8_t *rec, size_t len)
{
	RR_UNUSED(ctx);
	RR_UNUSED(rec);
	RR_UNUSED(len);
	return RR_ERR_IO;
}

static const rr_cert_row_t *find_row(const seen_rows_t *s, uint8_t kind, const char *name)
{
	for (size_t i = 0; i < s->count; i++) {
		if (s->rows[i].kind == kind && strcmp(s->rows[i].name, name) == 0) {
			return &s->rows[i];
		}
	}

	return NULL;
}

/*
 * After the connections of the tests before: each accepted chain gave its rows once, refused
 * chains gave none, and connecting again today sends nothing.
 */
static int test_cert_sightings(rr_net_peers_t *p, uint16_t port)
{
	static seen_rows_t s;
	uint8_t zero[RR_CERT_FP_BYTES];

	memset(&s, 0, sizeof(s));
	memset(zero, 0, sizeof(zero));
	CHECK(rr_net_peers_take_certs(p, 1000, collect, &s) == RR_OK);

	const rr_cert_row_t *client = find_row(&s, RR_CERT_KIND_LEAF, PRINCIPAL);
	const rr_cert_row_t *alice = find_row(&s, RR_CERT_KIND_LEAF, "spiffe://rr.test/ui/alice");
	const rr_cert_row_t *mid = find_row(&s, RR_CERT_KIND_CA, "CN=ui intermediate");

	CHECK(client != NULL && alice != NULL && mid != NULL);

	uint8_t client_fp[RR_CERT_FP_BYTES];

	memcpy(client_fp, client->fp, sizeof(client_fp));
	CHECK(memcmp(alice->issuer, mid->fp, RR_CERT_FP_BYTES) == 0);
	CHECK(memcmp(mid->issuer, zero, RR_CERT_FP_BYTES) != 0);
	CHECK(find_row(&s, RR_CERT_KIND_CA, "CN=ui scoped") != NULL);
	CHECK(find_row(&s, RR_CERT_KIND_LEAF, "spiffe://rr.test/ui/bob") != NULL);

	/* The trust anchor and refused chains give no row. */
	CHECK(find_row(&s, RR_CERT_KIND_CA, "CN=rr test ca") == NULL);
	CHECK(find_row(&s, RR_CERT_KIND_LEAF, "spiffe://rr.test/ui/lone") == NULL);
	CHECK(find_row(&s, RR_CERT_KIND_CA, "CN=second level") == NULL);
	CHECK(find_row(&s, RR_CERT_KIND_LEAF, "spiffe://other.test/ui/eve") == NULL);

	for (size_t i = 0; i < s.count; i++) {
		CHECK(strncmp(s.rows[i].name, PREFIX, strlen(PREFIX)) != 0);
	}

	/* The same certificates again today: nothing new. */
	memset(&s, 0, sizeof(s));
	CHECK(connects_as(port, "client", PRINCIPAL) == 0);
	CHECK(connects_as(port, "alice", "spiffe://rr.test/ui/alice") == 0);
	CHECK(rr_net_peers_take_certs(p, 1000, collect, &s) == RR_OK);
	CHECK(s.records == 0);

	/* A new certificate of a known principal: one record, one leaf row. */
	CHECK(rrt_issue(&ca, PRINCIPAL, DIR_NAME "/client2.crt", DIR_NAME "/client2.key") == 0);
	CHECK(connects_as(port, "client2", PRINCIPAL) == 0);
	CHECK(rr_net_peers_take_certs(p, 1000, collect, &s) == RR_OK);
	CHECK(s.records == 1 && s.count == 1 && s.rows[0].kind == RR_CERT_KIND_LEAF);
	CHECK(memcmp(s.rows[0].fp, client_fp, RR_CERT_FP_BYTES) != 0);

	/* The reader takes at most max records, and an error from fn stops it with that record gone. */
	CHECK(rrt_issue(&ca, PRINCIPAL, DIR_NAME "/client3.crt", DIR_NAME "/client3.key") == 0);
	CHECK(rrt_issue(&ca, PRINCIPAL, DIR_NAME "/client4.crt", DIR_NAME "/client4.key") == 0);
	CHECK(rrt_issue(&ca, PRINCIPAL, DIR_NAME "/client5.crt", DIR_NAME "/client5.key") == 0);
	CHECK(connects_as(port, "client3", PRINCIPAL) == 0);
	CHECK(connects_as(port, "client4", PRINCIPAL) == 0);
	CHECK(connects_as(port, "client5", PRINCIPAL) == 0);
	memset(&s, 0, sizeof(s));
	CHECK(rr_net_peers_take_certs(p, 1, collect, &s) == RR_OK && s.records == 1);
	CHECK(rr_net_peers_take_certs(p, 1000, refuse_record, NULL) == RR_ERR_IO);
	CHECK(rr_net_peers_take_certs(p, 1000, collect, &s) == RR_OK && s.records == 2);
	CHECK(rr_net_peers_take_certs(p, 1000, collect, &s) == RR_OK && s.records == 2);
	return 0;
}

/* A CA under parent whose subject is cut at RR_CERT_NAME_MAX: 40 OUs of 60 bytes. */
static int long_ca(rrt_ca_t *sub, const rrt_ca_t *parent, int tag)
{
	char unit[61];
	X509_NAME *name = X509_NAME_new();

	CHECK(name != NULL && rrt_ca_create_sub(sub, parent, "long", -1, NULL) == 0);
	snprintf(unit, sizeof(unit), "%05d", tag);
	memset(unit + 5, 'u', sizeof(unit) - 6);
	unit[sizeof(unit) - 1] = '\0';

	for (int i = 0; i < 40; i++) {
		CHECK(X509_NAME_add_entry_by_txt(name, "OU", MBSTRING_ASC, (const unsigned char *) unit, -1,
		                                 -1, 0) == 1);
	}

	CHECK(X509_set_subject_name(sub->cert, name) == 1);
	CHECK(X509_sign(sub->cert, parent->key, EVP_sha256()) > 0);
	X509_NAME_free(name);
	return 0;
}

#define FILL_CONNECTS 10

/*
 * Records of about 8.6 KB (four intermediates with cut subjects) overflow the ring. A dropped
 * record is not marked sent: its chain comes again at the next connect; a delivered one does not.
 */
static int test_cert_ring_full(rr_net_peers_t *p, uint16_t port)
{
	static seen_rows_t s;
	rrt_ca_t cas[FILL_CONNECTS][4];
	char name[32];
	char uri[64];

	for (int k = 0; k < FILL_CONNECTS; k++) {
		const rrt_ca_t *chain[4];

		for (int j = 0; j < 4; j++) {
			CHECK(long_ca(&cas[k][j], j == 0 ? &ca : &cas[k][j - 1], k * 4 + j) == 0);
			chain[3 - j] = &cas[k][j];
		}

		snprintf(name, sizeof(name), "fill%d", k);
		snprintf(uri, sizeof(uri), "spiffe://rr.test/fill/%d", k);
		CHECK(issue_chain(&cas[k][3], chain, 4, uri, name) == 0);
		CHECK(connects_as(port, name, uri) == 0);
	}

	memset(&s, 0, sizeof(s));
	CHECK(rr_net_peers_take_certs(p, 1000, collect_records, &s) == RR_OK);

	size_t kept = s.records;

	CHECK(kept >= 1 && kept < FILL_CONNECTS);

	for (int k = 0; k < FILL_CONNECTS; k++) {
		snprintf(name, sizeof(name), "fill%d", k);
		snprintf(uri, sizeof(uri), "spiffe://rr.test/fill/%d", k);
		CHECK(connects_as(port, name, uri) == 0);
	}

	memset(&s, 0, sizeof(s));
	CHECK(rr_net_peers_take_certs(p, 1000, collect_records, &s) == RR_OK);
	CHECK(s.records == FILL_CONNECTS - kept);

	for (int k = 0; k < FILL_CONNECTS; k++) {
		for (int j = 0; j < 4; j++) {
			rrt_ca_free(&cas[k][j]);
		}
	}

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
	rr_net_client_limits_t lim = {0, 1, 0, 7, 0, false, 0, 0};

	CHECK(start(&hooks, &p, &port) == 0);
	CHECK(open_client(&a, port, "client") == 0 && send_hello(&a, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_hello(&a, &h) == 0 && h.txn_max_messages == 100);

	/* A lower limit refuses the next connection. The open one stays. */
	rr_net_peers_set_client_limits(p, &lim);
	CHECK(open_client(&b, port, "client") == 0 && send_hello(&b, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_error(&b, RR_NET_ERR_TOO_MANY_CONNECTIONS) == 0);
	rrt_client_close(&b);

	/* A limit above the start value is held at the start value. New hellos show the new values. */
	lim.max_connections = 9;
	rr_net_peers_set_client_limits(p, &lim);
	CHECK(open_client(&b, port, "client") == 0 && send_hello(&b, RR_NET_CLIENT_VERSION) == 0);
	CHECK(expect_hello(&b, &h) == 0 && h.txn_max_messages == 7);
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

static unsigned classified;

static int classify(void *ctx, const char *principal)
{
	(void) ctx;
	classified++;

	if (strcmp(principal, PRINCIPAL_ADM) == 0) {
		return RR_NET_CLASS_ADMIN;
	}

	return strcmp(principal, PRINCIPAL_MON) == 0 ? RR_NET_CLASS_MONITOR : RR_NET_CLASS_NORMAL;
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
	                               .classify = classify,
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

	/* Only the chain that verified against the client CA was recorded. */
	static seen_rows_t seen;

	memset(&seen, 0, sizeof(seen));
	CHECK(rr_net_peers_take_certs(p, 1000, collect, &seen) == RR_OK);
	CHECK(seen.records == 1);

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
	uint16_t port = rrt_free_port();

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

int main(void)
{
	rr_net_client_hooks_t hooks = {
	    .handle = handle, .max_connections = 8, .max_message_bytes = 1u << 20};
	rr_net_peers_t *p = NULL;
	uint16_t port = 0;

	rr_log_set_level(RR_LOG_ERROR);

	if (make_pki() != 0 || start(&hooks, &p, &port) != 0) {
		return 1;
	}

	int rc = test_handshake_and_request(port) || test_refusals(port) ||
	         test_intermediate_client(port) || test_cert_sightings(p, port) ||
	         test_cert_ring_full(p, port);

	rr_net_peers_stop(p);

	if (rc != 0 || test_connection_limit() != 0 || test_live_limits() != 0 ||
	    test_reserved_slots() != 0 || test_node_only_listener() != 0 ||
	    test_stop_with_clients() != 0 || test_separate_cas() != 0 ||
	    test_separate_cas_dial() != 0 || test_accept_hooks() != 0 || test_accept_reject() != 0) {
		return 1;
	}

	rrt_ca_free(&ca);
	rrt_ca_free(&other_ca);
	puts("net_client: ok");
	return 0;
}
