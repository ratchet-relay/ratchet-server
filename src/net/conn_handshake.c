#include <openssl/err.h>
#include <openssl/x509v3.h>
#include <stdio.h>
#include <string.h>

#include "net_conn_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/frame.h"
#include "ratchet/net/node_address.h"
#include "ratchet/platform/wakeup.h"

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

void rr_net_conn_free(rr_net_conn_t *c)
{
	if (c == NULL) {
		return;
	}

	SSL_free(c->ssl);
	rr_socket_close(&c->sock);
	rr_free(c);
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

static rr_status_t blocking_read(rr_net_conn_t *c, uint8_t *buf, size_t len)
{
	size_t got = 0;

	while (got < len) {
		size_t n = 0;

		ERR_clear_error();

		if (SSL_read_ex(c->ssl, buf + got, len - got, &n) != 1) {
			ERR_clear_error();
			return RR_ERR_IO;
		}

		got += n;
	}

	return RR_OK;
}

static rr_status_t blocking_write(rr_net_conn_t *c, const uint8_t *buf, size_t len)
{
	size_t sent = 0;

	while (sent < len) {
		size_t n = 0;

		ERR_clear_error();

		if (SSL_write_ex(c->ssl, buf + sent, len - sent, &n) != 1) {
			ERR_clear_error();
			return RR_ERR_IO;
		}

		sent += n;
	}

	return RR_OK;
}

static rr_status_t send_hello(rr_net_conn_t *c, uint32_t my_id, bool fresh, uint32_t group_id)
{
	uint8_t frame[RR_NET_FRAME_HEADER_BYTES + RR_NET_HELLO_BYTES];
	rr_net_hello_t h = {my_id, group_id, fresh};

	rr_net_hello_encode(&h, frame + RR_NET_FRAME_HEADER_BYTES);
	rr_net_frame_header_encode(frame, RR_NET_FRAME_HELLO, frame + RR_NET_FRAME_HEADER_BYTES,
	                           RR_NET_HELLO_BYTES);

	return blocking_write(c, frame, sizeof(frame));
}

_Static_assert(RR_NET_HELLO_BYTES == RR_NET_CLIENT_HELLO_BYTES, "one buffer holds either hello");
_Static_assert(RR_NET_CLIENT_HELLO_BYTES <= RR_NET_CLIENT_PREAUTH_MAX,
               "the hello fits before auth");

/* The HELLO that a node answers with: it must come from expect_id in this group. */
static rr_status_t read_node_hello(rr_net_conn_t *c, int32_t expect_id, uint32_t group_id)
{
	uint8_t frame[RR_NET_FRAME_HEADER_BYTES + RR_NET_HELLO_BYTES];
	rr_net_frame_header_t fh = {0, 0, 0};
	rr_net_hello_t h = {0, 0, false};
	rr_status_t st = blocking_read(c, frame, RR_NET_FRAME_HEADER_BYTES);

	if (st == RR_OK) {
		st = rr_net_frame_header_decode(frame, &fh);
	}

	if (st != RR_OK || fh.type != RR_NET_FRAME_HELLO || fh.body_len != RR_NET_HELLO_BYTES) {
		return RR_ERR_CORRUPT;
	}

	st = blocking_read(c, frame + RR_NET_FRAME_HEADER_BYTES, RR_NET_HELLO_BYTES);

	if (st == RR_OK) {
		st = rr_net_frame_check(frame, frame + RR_NET_FRAME_HEADER_BYTES, RR_NET_HELLO_BYTES);
	}

	if (st == RR_OK) {
		st = rr_net_hello_decode(frame + RR_NET_FRAME_HEADER_BYTES, RR_NET_HELLO_BYTES, &h);
	}

	if (st != RR_OK || h.group_id != group_id || h.node_id != (uint32_t) expect_id) {
		RR_LOG_WARN("the HELLO of node %d names node %u in group %u, not the node that was dialed",
		            (int) expect_id, (unsigned) h.node_id, (unsigned) h.group_id);
		return RR_ERR_DENIED;
	}

	c->peer_fresh = h.fresh;
	return RR_OK;
}

/*
 * The first frame of an accepted connection: a HELLO or a CLIENT_HELLO of exactly the hello size.
 * Nothing else is read before the peer is known, so an unknown peer can make us read 20 bytes.
 */
static rr_status_t read_first_frame(rr_net_conn_t *c, rr_net_frame_header_t *fh, uint8_t *frame)
{
	rr_status_t st = blocking_read(c, frame, RR_NET_FRAME_HEADER_BYTES);

	if (st != RR_OK) {
		return st;
	}

	st = rr_net_frame_header_decode(frame, fh);

	if (st != RR_OK || (fh->type != RR_NET_FRAME_HELLO && fh->type != RR_NET_FRAME_CLIENT_HELLO) ||
	    fh->body_len > RR_NET_CLIENT_PREAUTH_MAX || fh->body_len != RR_NET_HELLO_BYTES) {
		return RR_ERR_CORRUPT;
	}

	st = blocking_read(c, frame + RR_NET_FRAME_HEADER_BYTES, RR_NET_HELLO_BYTES);

	if (st == RR_OK) {
		st = rr_net_frame_check(frame, frame + RR_NET_FRAME_HEADER_BYTES, RR_NET_HELLO_BYTES);
	}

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

static rr_status_t go_live(rr_net_conn_t *c)
{
	rr_status_t st = rr_socket_set_timeout(&c->sock, 0);

	return st == RR_OK ? rr_socket_set_nonblocking(&c->sock, true) : st;
}

rr_status_t rr_net_conn_dial(const rr_net_tls_t *t, const char *host, uint16_t port,
                             int32_t expect_id, uint32_t my_id, bool my_fresh, uint32_t group_id,
                             uint32_t timeout_ms, rr_net_conn_t **out)
{
	rr_socket_t sock;
	rr_status_t st = rr_socket_connect(host, port, timeout_ms, &sock);

	if (st != RR_OK) {
		return st;
	}

	rr_net_conn_t *c = conn_new(t, sock);

	if (c == NULL) {
		return RR_ERR_NOMEM;
	}

	st = rr_socket_set_timeout(&c->sock, timeout_ms);

	if (st == RR_OK) {
		ERR_clear_error();

		if (SSL_connect(c->ssl) != 1) {
			RR_LOG_DEBUG("TLS handshake to node %d failed, OpenSSL error %lu", (int) expect_id,
			             (unsigned long) ERR_peek_last_error());
			ERR_clear_error();
			st = RR_ERR_CRYPTO;
		}
	}

	if (st == RR_OK && rr_net_tls_check_chain(t, c->ssl, RR_NET_CA_NODE, true) != RR_OK) {
		RR_LOG_WARN("the certificate of node %d is not from the node CA", (int) expect_id);
		st = RR_ERR_DENIED;
	}

	if (st == RR_OK && peer_address(c) != RR_OK) {
		RR_LOG_WARN("the certificate of node %d carries no single node address (host = %s, "
		            "port = %u)",
		            (int) expect_id, host, (unsigned) port);
		st = RR_ERR_DENIED;
	}

	if (st == RR_OK && (c->peer_port != port || strcmp(c->peer_host, host) != 0)) {
		RR_LOG_WARN("the certificate of node %d names %s:%u, not the address that was dialed "
		            "(host = %s, port = %u)",
		            (int) expect_id, c->peer_host, (unsigned) c->peer_port, host, (unsigned) port);
		st = RR_ERR_DENIED;
	}

	if (st == RR_OK) {
		st = send_hello(c, my_id, my_fresh, group_id);
	}

	if (st == RR_OK) {
		st = read_node_hello(c, expect_id, group_id);
	}

	if (st == RR_OK) {
		st = go_live(c);
	}

	if (st != RR_OK) {
		rr_net_conn_free(c);
		return st;
	}

	c->peer_id = expect_id;
	*out = c;
	return RR_OK;
}

/* A HELLO: the certificate must carry the name of the node id in it, and the group must match. */
static rr_status_t accept_node(const rr_net_tls_t *t, rr_net_conn_t *c, const uint8_t *body,
                               uint32_t group_id)
{
	rr_net_hello_t h = {0, 0, false};
	rr_status_t st = rr_net_hello_decode(body, RR_NET_HELLO_BYTES, &h);

	if (st == RR_OK && (h.group_id != group_id || h.node_id == 0 || h.node_id > INT32_MAX)) {
		st = RR_ERR_INVALID;
	}

	if (st == RR_OK && rr_net_tls_check_chain(t, c->ssl, RR_NET_CA_NODE, false) != RR_OK) {
		RR_LOG_WARN("a link claims to be node %u but its certificate is not from the node CA",
		            (unsigned) h.node_id);
		st = RR_ERR_DENIED;
	}

	if (st == RR_OK && peer_address(c) != RR_OK) {
		RR_LOG_WARN("a link claims to be node %u but its certificate carries no single node "
		            "address",
		            (unsigned) h.node_id);
		st = RR_ERR_DENIED;
	}

	if (st == RR_OK) {
		c->peer_id = (int32_t) h.node_id;
		c->peer_fresh = h.fresh;
	}

	return st;
}

rr_status_t rr_net_conn_accept(const rr_net_tls_t *t, rr_socket_t sock, uint32_t group_id,
                               uint32_t my_id, bool my_fresh, bool allow_clients,
                               uint32_t timeout_ms, rr_net_accepted_t *out)
{
	rr_net_conn_t *c = conn_new(t, sock);
	rr_net_frame_header_t fh = {0, 0, 0};
	uint8_t frame[RR_NET_FRAME_HEADER_BYTES + RR_NET_HELLO_BYTES];
	rr_status_t st = c != NULL ? rr_socket_set_timeout(&c->sock, timeout_ms) : RR_ERR_NOMEM;

	if (c == NULL) {
		return st;
	}

	memset(out, 0, sizeof(*out));

	if (st == RR_OK) {
		ERR_clear_error();

		if (SSL_accept(c->ssl) != 1) {
			RR_LOG_DEBUG("TLS handshake from a peer failed, OpenSSL error %lu",
			             (unsigned long) ERR_peek_last_error());
			ERR_clear_error();
			st = RR_ERR_CRYPTO;
		}
	}

	if (st == RR_OK) {
		st = read_first_frame(c, &fh, frame);
	}

	if (st == RR_OK && fh.type == RR_NET_FRAME_HELLO) {
		out->kind = RR_NET_ACCEPT_NODE;
		st = accept_node(t, c, frame + RR_NET_FRAME_HEADER_BYTES, group_id);

		if (st == RR_OK) {
			st = send_hello(c, my_id, my_fresh, group_id);
		}
	} else if (st == RR_OK && !allow_clients) {
		st = RR_ERR_DENIED;
	} else if (st == RR_OK) {
		out->kind = RR_NET_ACCEPT_CLIENT;
		st = rr_net_client_hello_decode(frame + RR_NET_FRAME_HEADER_BYTES, RR_NET_HELLO_BYTES,
		                                &out->client);

		if (st == RR_OK) {
			st = rr_net_tls_check_chain(t, c->ssl, RR_NET_CA_CLIENT, false);
		}

		if (st == RR_OK) {
			st = client_principal(c->ssl, out->principal, sizeof(out->principal));
		}
	}

	if (st == RR_OK) {
		st = go_live(c);
	}

	if (st != RR_OK) {
		rr_net_conn_free(c);
		return st;
	}

	out->conn = c;
	return RR_OK;
}
