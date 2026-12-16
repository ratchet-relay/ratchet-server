/* SPDX-License-Identifier: AGPL-3.0-only */

#include <openssl/err.h>
#include <openssl/x509v3.h>
#include <string.h>

#include "net_conn_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/frame.h"
#include "ratchet/net/node_address.h"
#include "ratchet/platform/socket.h"
#include "ratchet/platform/wakeup.h"

enum {
	HS_TLS = 0,
	HS_HELLO_OUT,
	HS_HELLO_IN_HEAD,
	HS_HELLO_IN_BODY,
	HS_FIRST_HEAD,
	HS_FIRST_BODY,
	HS_LINGER,
	HS_DONE
};

#define LINGER_DROP_MAX 65536u /* bytes dropped per step, so one peer cannot hold the loop */

_Static_assert(RR_NET_HELLO_BYTES == RR_NET_CLIENT_HELLO_BYTES, "one buffer holds either hello");
_Static_assert(RR_NET_CLIENT_HELLO_BYTES <= RR_NET_CLIENT_PREAUTH_MAX,
               "the hello fits before auth");
_Static_assert(RR_NET_FRAME_HEADER_BYTES + RR_NET_HELLO_BYTES <= UINT8_MAX,
               "pos counts the buffer");

/* Takes the socket. On a failure the socket is closed and NULL comes back. */
static rr_net_conn_t *conn_new(const rr_net_tls_t *t, rr_socket_t sock)
{
	rr_net_conn_t *c = RR_NEW(RR_MEM_NET, rr_net_conn_t);

	if (c == NULL) {
		rr_socket_close(&sock);
		return NULL;
	}

	c->sock = sock;
	c->ssl = SSL_new(t->ctx);

	if (c->ssl == NULL || SSL_set_fd(c->ssl, sock.fd) != 1) {
		ERR_clear_error();
		rr_net_conn_free(c);
		return NULL;
	}

	return c;
}

/* The peer certificate must carry exactly one node address. Other names are ignored. */
static rr_status_t peer_address(rr_net_conn_t *c)
{
	X509 *cert = SSL_get1_peer_certificate(c->ssl);
	rr_status_t st = RR_ERR_DENIED;

	if (cert != NULL && rr_net_x509_node_address(cert, c->peer_host, &c->peer_port) == RR_OK) {
		st = RR_OK;
	}

	X509_free(cert);
	return st;
}

/*
 * The principal is the first URI SAN that starts with spiffe:// and has only printable bytes. A
 * name under spiffe://<domain>/node/ is reserved for nodes and never makes a client principal.
 */
static rr_status_t client_principal(const SSL *ssl, char *out, size_t cap)
{
	static const char scheme[] = "spiffe://";
	const size_t scheme_len = sizeof(scheme) - 1u;
	rr_status_t st = RR_ERR_DENIED;
	X509 *cert = SSL_get1_peer_certificate(ssl);

	if (cert == NULL) {
		return RR_ERR_DENIED;
	}

	GENERAL_NAMES *names = X509_get_ext_d2i(cert, NID_subject_alt_name, NULL, NULL);

	for (int i = 0; names != NULL && i < sk_GENERAL_NAME_num(names) && st != RR_OK; i++) {
		const GENERAL_NAME *g = sk_GENERAL_NAME_value(names, i);

		if (g->type != GEN_URI) {
			continue;
		}

		unsigned char *utf8 = NULL;
		int len = ASN1_STRING_to_UTF8(&utf8, g->d.uniformResourceIdentifier);
		bool ok =
		    len > (int) scheme_len && (size_t) len < cap && memcmp(utf8, scheme, scheme_len) == 0;

		if (ok && rr_net_node_space((const char *) utf8, (size_t) len)) {
			ok = false;
		}

		for (int k = 0; ok && k < len; k++) {
			ok = utf8[k] > 0x20 && utf8[k] < 0x7f;
		}

		if (ok) {
			memcpy(out, utf8, (size_t) len);
			out[len] = '\0';
			st = RR_OK;
		}

		OPENSSL_free(utf8);
	}

	GENERAL_NAMES_free(names);
	X509_free(cert);
	return st;
}

/* What the socket waits for after an OpenSSL call that did not succeed. Clears the error queue. */
static rr_net_io_t ssl_want(const SSL *ssl, int rc)
{
	int err = SSL_get_error(ssl, rc);

	ERR_clear_error();

	if (err == SSL_ERROR_WANT_READ) {
		return RR_NET_IO_WANT_READ;
	}

	return err == SSL_ERROR_WANT_WRITE ? RR_NET_IO_WANT_WRITE : RR_NET_IO_CLOSED;
}

/* Fill buf up to len bytes. DONE when it holds them, CLOSED when the connection failed. */
static rr_net_io_t read_to(rr_net_hs_t *h, size_t len)
{
	while (h->pos < len) {
		size_t n = 0;

		ERR_clear_error();

		int rc = SSL_read_ex(h->conn->ssl, h->buf + h->pos, len - h->pos, &n);

		if (rc != 1) {
			return ssl_want(h->conn->ssl, rc);
		}

		h->pos = (uint8_t) (h->pos + n);
	}

	return RR_NET_IO_DONE;
}

static rr_net_io_t write_all(rr_net_hs_t *h)
{
	while (h->pos < sizeof(h->buf)) {
		size_t n = 0;

		ERR_clear_error();

		int rc = SSL_write_ex(h->conn->ssl, h->buf + h->pos, sizeof(h->buf) - h->pos, &n);

		if (rc != 1) {
			return ssl_want(h->conn->ssl, rc);
		}

		h->pos = (uint8_t) (h->pos + n);
	}

	return RR_NET_IO_DONE;
}

static void hello_out(rr_net_hs_t *h)
{
	rr_net_hello_t hello = {h->my_id, h->my_fresh};

	rr_net_hello_encode(&hello, h->buf + RR_NET_FRAME_HEADER_BYTES);
	rr_net_frame_header_encode(h->buf, RR_NET_FRAME_HELLO, h->buf + RR_NET_FRAME_HEADER_BYTES,
	                           RR_NET_HELLO_BYTES);
	h->pos = 0;
	h->phase = HS_HELLO_OUT;
}

/* The certificate of the node that was dialed: node CA, one node address, the one dialed. */
static rr_status_t check_dialed(const rr_net_hs_t *h)
{
	rr_net_conn_t *c = h->conn;

	if (rr_net_tls_check_chain(h->tls, c->ssl, RR_NET_CA_NODE, true) != RR_OK) {
		RR_LOG_WARN("the certificate of node %d is not from the node CA", (int) h->expect_id);
		return RR_ERR_DENIED;
	}

	if (peer_address(c) != RR_OK) {
		RR_LOG_WARN("the certificate of node %d carries no single node address (host = %s, "
		            "port = %u)",
		            (int) h->expect_id, h->host, (unsigned) h->port);
		return RR_ERR_DENIED;
	}

	if (c->peer_port != h->port || strcmp(c->peer_host, h->host) != 0) {
		RR_LOG_WARN("the certificate of node %d names %s:%u, not the address that was dialed "
		            "(host = %s, port = %u)",
		            (int) h->expect_id, c->peer_host, (unsigned) c->peer_port, h->host,
		            (unsigned) h->port);
		return RR_ERR_DENIED;
	}

	return RR_OK;
}

/* The first queued error says the peer certificate was refused: untrusted, expired or missing. */
static bool cert_refused(void)
{
	unsigned long e = ERR_peek_error();
	int reason = ERR_GET_REASON(e);

	return ERR_GET_LIB(e) == ERR_LIB_SSL && (reason == SSL_R_CERTIFICATE_VERIFY_FAILED ||
	                                         reason == SSL_R_PEER_DID_NOT_RETURN_A_CERTIFICATE);
}

static rr_status_t tls_step(rr_net_hs_t *h, rr_net_io_t *want)
{
	ERR_clear_error();

	int rc = h->dial ? SSL_connect(h->conn->ssl) : SSL_accept(h->conn->ssl);

	if (rc != 1) {
		int err = SSL_get_error(h->conn->ssl, rc);

		if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
			ERR_clear_error();
			*want = err == SSL_ERROR_WANT_READ ? RR_NET_IO_WANT_READ : RR_NET_IO_WANT_WRITE;
			return RR_OK;
		}

		if (h->dial) {
			RR_LOG_DEBUG("TLS handshake to node %d failed, OpenSSL error %lu", (int) h->expect_id,
			             (unsigned long) ERR_peek_last_error());
		} else {
			RR_LOG_DEBUG("TLS handshake from a peer failed, OpenSSL error %lu",
			             (unsigned long) ERR_peek_last_error());
		}

		bool wait_close = !h->dial && cert_refused();

		ERR_clear_error();

		/* A close with unread bytes resets the connection, which can drop the alert just sent. */
		if (wait_close && rr_socket_shutdown_write(&h->conn->sock) == RR_OK) {
			h->phase = HS_LINGER;
			return RR_OK;
		}

		return RR_ERR_CRYPTO;
	}

	if (!h->dial) {
		h->pos = 0;
		h->phase = HS_FIRST_HEAD;
		return RR_OK;
	}

	rr_status_t st = check_dialed(h);

	if (st == RR_OK) {
		hello_out(h);
	}

	return st;
}

/*
 * A header that may start a HELLO of the hello size. RR_ERR_CORRUPT for any other. Nothing else is
 * read before the peer is known, so an unknown peer can make the node read 24 bytes.
 */
static rr_status_t hello_head(const rr_net_hs_t *h, bool clients_too)
{
	rr_net_frame_header_t fh = {0, 0, 0, 0};
	rr_status_t st = rr_net_frame_header_decode(h->buf, &fh);
	bool type_ok =
	    fh.type == RR_NET_FRAME_HELLO || (clients_too && fh.type == RR_NET_FRAME_CLIENT_HELLO);

	if (st != RR_OK || !type_ok || fh.body_len > RR_NET_CLIENT_PREAUTH_MAX ||
	    fh.body_len != RR_NET_HELLO_BYTES) {
		return RR_ERR_CORRUPT;
	}

	return RR_OK;
}

/* The HELLO that a dialed node answers with: it must come from expect_id. */
static rr_status_t hello_in(rr_net_hs_t *h)
{
	const uint8_t *body = h->buf + RR_NET_FRAME_HEADER_BYTES;
	rr_net_hello_t hello = {0, false};
	rr_status_t st = rr_net_frame_check(h->buf, body, RR_NET_HELLO_BYTES);

	if (st == RR_OK) {
		st = rr_net_hello_decode(body, RR_NET_HELLO_BYTES, &hello);
	}

	if (st != RR_OK || hello.node_id != (uint32_t) h->expect_id) {
		RR_LOG_WARN("the HELLO of node %d names node %u, not the node that was dialed",
		            (int) h->expect_id, (unsigned) hello.node_id);
		return RR_ERR_DENIED;
	}

	h->conn->peer_fresh = hello.fresh;
	h->conn->peer_id = h->expect_id;
	h->phase = HS_DONE;
	return RR_OK;
}

/* A HELLO on an accepted connection: the certificate must carry the name of a node. */
static rr_status_t accept_node(rr_net_hs_t *h)
{
	rr_net_conn_t *c = h->conn;
	rr_net_hello_t hello = {0, false};
	rr_status_t st =
	    rr_net_hello_decode(h->buf + RR_NET_FRAME_HEADER_BYTES, RR_NET_HELLO_BYTES, &hello);

	if (st == RR_OK && (hello.node_id == 0 || hello.node_id > INT32_MAX)) {
		st = RR_ERR_INVALID;
	}

	if (st == RR_OK && rr_net_tls_check_chain(h->tls, c->ssl, RR_NET_CA_NODE, false) != RR_OK) {
		RR_LOG_WARN("a link claims to be node %u but its certificate is not from the node CA",
		            (unsigned) hello.node_id);
		st = RR_ERR_DENIED;
	}

	if (st == RR_OK && peer_address(c) != RR_OK) {
		RR_LOG_WARN("a link claims to be node %u but its certificate carries no single node "
		            "address",
		            (unsigned) hello.node_id);
		st = RR_ERR_DENIED;
	}

	if (st == RR_OK) {
		c->peer_id = (int32_t) hello.node_id;
		c->peer_fresh = hello.fresh;
		h->accepted->kind = RR_NET_ACCEPT_NODE;
		hello_out(h);
	}

	return st;
}

/* A CLIENT_HELLO: the client CA must vouch for the certificate, which names the principal. */
static rr_status_t accept_client(rr_net_hs_t *h)
{
	rr_net_accepted_t *out = h->accepted;

	if (!h->allow_clients) {
		return RR_ERR_DENIED;
	}

	out->kind = RR_NET_ACCEPT_CLIENT;

	rr_status_t st = rr_net_client_hello_decode(h->buf + RR_NET_FRAME_HEADER_BYTES,
	                                            RR_NET_HELLO_BYTES, &out->client);

	if (st == RR_OK) {
		st = rr_net_tls_check_chain(h->tls, h->conn->ssl, RR_NET_CA_CLIENT, false);
	}

	if (st == RR_OK) {
		st = client_principal(h->conn->ssl, out->principal, sizeof(out->principal));
	}

	if (st == RR_OK) {
		h->phase = HS_DONE;
	}

	return st;
}

/* The first frame of an accepted connection, read whole: a HELLO or a CLIENT_HELLO. */
static rr_status_t first_frame(rr_net_hs_t *h)
{
	rr_net_frame_header_t fh = {0, 0, 0, 0};
	rr_status_t st =
	    rr_net_frame_check(h->buf, h->buf + RR_NET_FRAME_HEADER_BYTES, RR_NET_HELLO_BYTES);

	if (st == RR_OK) {
		st = rr_net_frame_header_decode(h->buf, &fh);
	}

	if (st != RR_OK) {
		return st;
	}

	return fh.type == RR_NET_FRAME_HELLO ? accept_node(h) : accept_client(h);
}

/* A refused certificate: drop what the peer sends until it closes, then fail as the refusal did. */
static rr_status_t linger(const rr_net_hs_t *h, rr_net_io_t *want)
{
	bool eof = false;
	rr_status_t st = rr_socket_drain(&h->conn->sock, LINGER_DROP_MAX, &eof);

	if (st != RR_OK || eof) {
		return RR_ERR_CRYPTO;
	}

	*want = RR_NET_IO_WANT_READ;
	return RR_OK;
}

/* Run the phase the handshake is in. Leaves *want DONE when the next phase can run at once. */
static rr_status_t advance(rr_net_hs_t *h, rr_net_io_t *want)
{
	const size_t whole = RR_NET_FRAME_HEADER_BYTES + RR_NET_HELLO_BYTES;
	rr_net_io_t io = RR_NET_IO_DONE;
	rr_status_t st = RR_OK;

	switch (h->phase) {
		case HS_TLS:
			return tls_step(h, want);
		case HS_HELLO_OUT:
			io = write_all(h);

			if (io == RR_NET_IO_DONE) {
				h->pos = 0;
				h->phase = h->dial ? HS_HELLO_IN_HEAD : HS_DONE;
			}

			break;
		case HS_HELLO_IN_HEAD:
		case HS_FIRST_HEAD:
			io = read_to(h, RR_NET_FRAME_HEADER_BYTES);

			if (io == RR_NET_IO_DONE) {
				st = hello_head(h, h->phase == HS_FIRST_HEAD);
				h->phase = h->phase == HS_FIRST_HEAD ? HS_FIRST_BODY : HS_HELLO_IN_BODY;
			}

			break;
		case HS_HELLO_IN_BODY:
		case HS_FIRST_BODY:
			io = read_to(h, whole);

			if (io == RR_NET_IO_DONE) {
				st = h->phase == HS_FIRST_BODY ? first_frame(h) : hello_in(h);
			}

			break;
		case HS_LINGER:
			return linger(h, want);
		default:
			return RR_ERR_INVALID;
	}

	if (io == RR_NET_IO_CLOSED) {
		return RR_ERR_IO;
	}

	*want = io;
	return st;
}

static rr_status_t start(rr_net_hs_t *h, const rr_net_tls_t *t, rr_socket_t sock)
{
	memset(h, 0, sizeof(*h));
	h->tls = t;
	h->conn = conn_new(t, sock);

	if (h->conn == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_status_t st = rr_socket_set_nonblocking(&h->conn->sock, true);

	if (st != RR_OK) {
		rr_net_hs_end(h);
	}

	return st;
}

rr_status_t rr_net_hs_start_dial(rr_net_hs_t *h, const rr_net_tls_t *t, rr_socket_t sock,
                                 const char *host, uint16_t port, int32_t expect_id, uint32_t my_id,
                                 bool my_fresh)
{
	size_t len = strlen(host);

	if (len > RR_NODE_HOST_MAX) {
		rr_socket_close(&sock);
		return RR_ERR_INVALID;
	}

	rr_status_t st = start(h, t, sock);

	if (st == RR_OK) {
		memcpy(h->host, host, len + 1u);
		h->port = port;
		h->expect_id = expect_id;
		h->my_id = my_id;
		h->my_fresh = my_fresh;
		h->dial = true;
	}

	return st;
}

rr_status_t rr_net_hs_start_accept(rr_net_hs_t *h, const rr_net_tls_t *t, rr_socket_t sock,
                                   uint32_t my_id, bool my_fresh, bool allow_clients,
                                   rr_net_accepted_t *out)
{
	memset(out, 0, sizeof(*out));

	rr_status_t st = start(h, t, sock);

	if (st == RR_OK) {
		h->accepted = out;
		h->my_id = my_id;
		h->my_fresh = my_fresh;
		h->allow_clients = allow_clients;
	}

	return st;
}

rr_status_t rr_net_hs_step(rr_net_hs_t *h, rr_net_io_t *want)
{
	rr_status_t st = h->conn != NULL ? RR_OK : RR_ERR_INVALID;

	*want = RR_NET_IO_DONE;

	while (st == RR_OK && *want == RR_NET_IO_DONE && h->phase != HS_DONE) {
		st = advance(h, want);
	}

	if (st != RR_OK) {
		*want = RR_NET_IO_DONE;
		rr_net_hs_end(h);
	}

	return st;
}

rr_net_conn_t *rr_net_hs_take(rr_net_hs_t *h)
{
	if (h->phase != HS_DONE) {
		return NULL;
	}

	rr_net_conn_t *c = h->conn;

	h->conn = NULL;
	return c;
}

void rr_net_hs_end(rr_net_hs_t *h)
{
	rr_net_conn_free(h->conn);
	h->conn = NULL;
}
