/* SPDX-License-Identifier: Apache-2.0 */

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <stdbool.h>
#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/frame.h"
#include "ratchet/platform/clock.h"

/* A frame with a body up to this size is sent from the stack. */
#define SMALL_BODY_BYTES 64u

_Static_assert(RR_NET_CLIENT_BODY_MAX % RRCI_BUF_STEP_BYTES == 0, "the buffer grows in steps");

/* Alerts by which the peer refuses the client certificate: no retry can help. */
static const int cert_alerts[] = {
    SSL_R_SSLV3_ALERT_BAD_CERTIFICATE,      SSL_R_SSLV3_ALERT_UNSUPPORTED_CERTIFICATE,
    SSL_R_SSLV3_ALERT_CERTIFICATE_REVOKED,  SSL_R_SSLV3_ALERT_CERTIFICATE_EXPIRED,
    SSL_R_SSLV3_ALERT_CERTIFICATE_UNKNOWN,  SSL_R_TLSV1_ALERT_UNKNOWN_CA,
    SSL_R_TLSV13_ALERT_CERTIFICATE_REQUIRED};

/* True when the first queued OpenSSL error, the one SSL_get_error reads, is a certificate alert. */
static bool cert_refused(void)
{
	unsigned long e = ERR_peek_error();

	if (ERR_GET_LIB(e) != ERR_LIB_SSL) {
		return false;
	}

	for (size_t i = 0; i < sizeof(cert_alerts) / sizeof(cert_alerts[0]); i++) {
		if (ERR_GET_REASON(e) == cert_alerts[i]) {
			return true;
		}
	}

	return false;
}

/* The status of a failed SSL call. RRC_OK when a signal interrupted it: make the call again. */
static rrc_status_t ssl_fail(const SSL *ssl, int ret, rrc_status_t other)
{
	rr_socket_fail_t why = rr_socket_fail_reason();
	int err = SSL_get_error(ssl, ret);
	bool refused = err == SSL_ERROR_SSL && cert_refused();

	ERR_clear_error();

	if (refused) {
		return RRC_ERR_TLS;
	}

	if ((err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) &&
	    why == RR_SOCKET_FAIL_INTERRUPTED) {
		return RRC_OK;
	}

	if ((err == SSL_ERROR_SYSCALL || err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) &&
	    why == RR_SOCKET_FAIL_TIMEOUT) {
		return RRC_ERR_TIMEOUT;
	}

	return other;
}

static rrc_status_t make_ctx(rrc_conn_t *c)
{
	c->ctx = SSL_CTX_new(TLS_client_method());

	if (c->ctx == NULL || SSL_CTX_set_min_proto_version(c->ctx, TLS1_3_VERSION) != 1 ||
	    SSL_CTX_use_certificate_chain_file(c->ctx, c->cert_file) != 1 ||
	    SSL_CTX_use_PrivateKey_file(c->ctx, c->key_file, SSL_FILETYPE_PEM) != 1 ||
	    SSL_CTX_check_private_key(c->ctx) != 1 ||
	    SSL_CTX_load_verify_locations(c->ctx, c->ca_file, NULL) != 1) {
		ERR_clear_error();
		SSL_CTX_free(c->ctx);
		c->ctx = NULL;
		return RRC_ERR_TLS;
	}

	SSL_CTX_set_verify(c->ctx, SSL_VERIFY_PEER, NULL);
	return RRC_OK;
}

void rrci_link_close(rrc_conn_t *c)
{
	if (c->ssl != NULL) {
		SSL_free(c->ssl);
		c->ssl = NULL;
	}

	rr_socket_close(&c->sock);
	/* An error the closed link left queued would pass for the caller's own. */
	ERR_clear_error();
}

void rrci_link_end(rrc_conn_t *c)
{
	if (c->ssl != NULL) {
		int rc = SSL_shutdown(c->ssl);
		rr_status_t st = rr_socket_finish(
		    &c->sock, c->timeout_ms < RRCI_END_WAIT_MS ? c->timeout_ms : RRCI_END_WAIT_MS);

		RR_UNUSED(rc);
		RR_UNUSED(st);
	}

	rrci_link_close(c);
}

rrc_status_t rrci_link_check_identity(const rrc_conn_t *c)
{
	X509 *cert = SSL_get1_peer_certificate(c->ssl);
	GENERAL_NAMES *names = NULL;
	size_t want = strlen(c->server_id);
	bool wild = c->server_id[want - 1] == '*';
	rrc_status_t rc = RRC_ERR_IDENTITY;

	if (cert != NULL) {
		names = X509_get_ext_d2i(cert, NID_subject_alt_name, NULL, NULL);
	}

	for (int i = 0; names != NULL && i < sk_GENERAL_NAME_num(names); i++) {
		const GENERAL_NAME *gn = sk_GENERAL_NAME_value(names, i);

		if (gn->type != GEN_URI) {
			continue;
		}

		unsigned char *uri = NULL;
		int n = ASN1_STRING_to_UTF8(&uri, gn->d.uniformResourceIdentifier);

		if (n >= 0 && wild && (size_t) n >= want - 1 && memcmp(uri, c->server_id, want - 1) == 0) {
			rc = RRC_OK;
		} else if (n >= 0 && !wild && (size_t) n == want && memcmp(uri, c->server_id, want) == 0) {
			rc = RRC_OK;
		}

		OPENSSL_free(uri);
	}

	GENERAL_NAMES_free(names);
	X509_free(cert);
	return rc;
}

static rrc_status_t send_all(rrc_conn_t *c, const uint8_t *data, size_t len)
{
	size_t sent = 0;

	while (sent < len) {
		size_t n = 0;

		/* SSL_get_error reads the oldest queued error, so each SSL call starts with none. */
		ERR_clear_error();

		int ret = SSL_write_ex(c->ssl, data + sent, len - sent, &n);

		if (ret != 1) {
			rrc_status_t rc = ssl_fail(c->ssl, ret, RRC_ERR_IO);

			if (rc != RRC_OK) {
				return rc;
			}

			continue;
		}

		sent += n;
	}

	return RRC_OK;
}

/* *got counts the bytes read, also when the read fails. */
static rrc_status_t read_some(rrc_conn_t *c, uint8_t *buf, size_t len, size_t *got)
{
	*got = 0;

	while (*got < len) {
		size_t n = 0;

		ERR_clear_error();

		int ret = SSL_read_ex(c->ssl, buf + *got, len - *got, &n);

		if (ret != 1) {
			rrc_status_t rc = ssl_fail(c->ssl, ret, RRC_ERR_IO);

			if (rc != RRC_OK) {
				return rc;
			}

			continue;
		}

		*got += n;
	}

	return RRC_OK;
}

static rrc_status_t read_all(rrc_conn_t *c, uint8_t *buf, size_t len)
{
	size_t got = 0;

	return read_some(c, buf, len, &got);
}

rrc_status_t rrci_link_send(rrc_conn_t *c, uint8_t type, const uint8_t *body, size_t len)
{
	uint8_t small[RR_NET_FRAME_HEADER_BYTES + SMALL_BODY_BYTES];

	if (len > RR_NET_CLIENT_BODY_MAX) {
		return RRC_ERR_ARG;
	}

	uint8_t *frame =
	    len <= SMALL_BODY_BYTES ? small : rr_alloc(RR_MEM_CLIENT, RR_NET_FRAME_HEADER_BYTES + len);

	if (frame == NULL) {
		return RRC_ERR_NOMEM;
	}

	size_t n = rr_net_client_frame_build(frame, type, body, len);
	rrc_status_t rc = send_all(c, frame, n);

	if (frame != small) {
		rr_free(frame);
	}

	return rc;
}

static void mark_rx(rrc_conn_t *c)
{
	uint64_t now = 0;

	if (rr_clock_monotonic_us(&now) == RR_OK) {
		c->last_rx_us = now;
	}
}

static rrc_status_t answer_ping(rrc_conn_t *c, const uint8_t *body, size_t len)
{
	uint64_t token = 0;
	uint8_t out[RR_NET_PING_BYTES];

	if (rr_net_ping_decode(body, len, &token) != RR_OK) {
		return RRC_ERR_PROTOCOL;
	}

	rr_net_ping_encode(token, out);
	return rrci_link_send(c, RR_NET_FRAME_PONG, out, sizeof(out));
}

rrc_status_t rrci_link_recv(rrc_conn_t *c, uint8_t *type, uint8_t *body, size_t cap, size_t *len)
{
	for (;;) {
		uint8_t hdr[RR_NET_FRAME_HEADER_BYTES];
		rr_net_frame_header_t fh;
		rrc_status_t rc = read_all(c, hdr, sizeof(hdr));

		if (rc != RRC_OK) {
			return rc;
		}

		if (rr_net_frame_header_decode(hdr, &fh) != RR_OK || fh.body_len > cap) {
			return RRC_ERR_PROTOCOL;
		}

		rc = read_all(c, body, fh.body_len);

		if (rc != RRC_OK) {
			return rc;
		}

		if (rr_net_frame_check(hdr, body, fh.body_len) != RR_OK) {
			return RRC_ERR_PROTOCOL;
		}

		mark_rx(c);

		if (fh.type == RR_NET_FRAME_PING) {
			rc = answer_ping(c, body, fh.body_len);

			if (rc != RRC_OK) {
				return rc;
			}

			continue;
		}

		if (fh.type == RR_NET_FRAME_PONG) {
			continue;
		}

		*type = fh.type;
		*len = fh.body_len;
		return RRC_OK;
	}
}

void rrci_buf_free(rrci_buf_t *b)
{
	rr_free(b->data);
	b->data = NULL;
	b->cap = 0;
}

/* Make room for a body of len bytes. The old content is not kept. */
static rrc_status_t buf_fit(rrci_buf_t *b, size_t len)
{
	if (len <= b->cap) {
		return RRC_OK;
	}

	/* Whole steps: the largest body is a multiple of the step, so the buffer never passes it. */
	size_t cap = (len + RRCI_BUF_STEP_BYTES - 1u) / RRCI_BUF_STEP_BYTES * RRCI_BUF_STEP_BYTES;
	uint8_t *data = rr_alloc(RR_MEM_CLIENT, cap);

	if (data == NULL) {
		return RRC_ERR_NOMEM;
	}

	rr_free(b->data);
	b->data = data;
	b->cap = cap;
	return RRC_OK;
}

/* Wait until a frame may have started. RRC_ERR_TIMEOUT when the wait ended with nothing to read. */
static rrc_status_t wait_start(rrc_conn_t *c, uint64_t start_us, uint32_t wait_ms)
{
	uint64_t now = 0;

	if (SSL_has_pending(c->ssl) == 1) {
		return RRC_OK;
	}

	if (rr_clock_monotonic_us(&now) != RR_OK) {
		return RRC_ERR_IO;
	}

	uint64_t spent_ms = (now - start_us) / 1000u;
	rr_status_t st =
	    rr_socket_wait_readable(&c->sock, spent_ms < wait_ms ? (uint32_t) (wait_ms - spent_ms) : 0);

	if (st == RR_ERR_TIMEOUT) {
		return RRC_ERR_TIMEOUT;
	}

	return st == RR_OK ? RRC_OK : RRC_ERR_IO;
}

rrc_status_t rrci_link_recv_wait(rrc_conn_t *c, uint32_t wait_ms, rrci_buf_t *buf, uint8_t *type,
                                 size_t *len)
{
	uint64_t start = 0;

	*type = RRCI_NO_FRAME;
	*len = 0;

	if (rr_clock_monotonic_us(&start) != RR_OK) {
		return RRC_ERR_IO;
	}

	for (;;) {
		uint8_t hdr[RR_NET_FRAME_HEADER_BYTES];
		rr_net_frame_header_t fh;
		size_t got = 0;
		rrc_status_t rc = wait_start(c, start, wait_ms);

		if (rc == RRC_ERR_TIMEOUT) {
			return RRC_OK;
		}

		if (rc == RRC_OK) {
			rc = read_some(c, hdr, sizeof(hdr), &got);
		}

		/* What woke the wait was no frame data (a TLS record of its own): wait again. */
		if (rc == RRC_ERR_TIMEOUT && got == 0) {
			continue;
		}

		if (rc != RRC_OK) {
			return rc;
		}

		if (rr_net_frame_header_decode(hdr, &fh) != RR_OK) {
			return RRC_ERR_PROTOCOL;
		}

		rc = buf_fit(buf, fh.body_len);

		if (rc == RRC_OK) {
			rc = read_all(c, buf->data, fh.body_len);
		}

		if (rc != RRC_OK) {
			return rc;
		}

		if (rr_net_frame_check(hdr, buf->data, fh.body_len) != RR_OK) {
			return RRC_ERR_PROTOCOL;
		}

		mark_rx(c);

		if (fh.type == RR_NET_FRAME_PING) {
			rc = answer_ping(c, buf->data, fh.body_len);

			if (rc != RRC_OK) {
				return rc;
			}

			continue;
		}

		if (fh.type == RR_NET_FRAME_PONG) {
			continue;
		}

		*type = fh.type;
		*len = fh.body_len;
		return RRC_OK;
	}
}

/* A VERSION_REFUSED is valid only when the node's lowest is above what was sent. */
static rrc_status_t refused(rrc_conn_t *c, const uint8_t *body, size_t len)
{
	rr_net_version_refused_t v;

	if (rr_net_version_refused_decode(body, len, &v) != RR_OK || v.min <= RR_NET_CLIENT_VERSION) {
		return RRC_ERR_PROTOCOL;
	}

	c->node_versions = (rrc_versions_t) {v.min, v.max};
	return RRC_ERR_VERSION;
}

static rrc_status_t hello(rrc_conn_t *c)
{
	uint8_t out[RR_NET_CLIENT_HELLO_BYTES];
	uint8_t body[RRC_REPLY_MAX];
	uint8_t type = 0;
	size_t len = 0;
	rr_net_client_hello_t h = {RR_NET_CLIENT_VERSION, 0};
	rr_net_server_hello_t sh;
	rr_net_error_t e;
	uint16_t version = 0;

	c->node_versions = (rrc_versions_t) {0, 0};
	c->last_version = 0;
	rr_net_client_hello_encode(&h, out);

	rrc_status_t rc = rrci_link_send(c, RR_NET_FRAME_CLIENT_HELLO, out, sizeof(out));

	if (rc == RRC_OK) {
		rc = rrci_link_recv(c, &type, body, sizeof(body), &len);
	}

	if (rc != RRC_OK) {
		return rc;
	}

	if (type == RR_NET_FRAME_ERROR && rr_net_error_decode(body, len, &e) == RR_OK) {
		c->server_error = e.code;
		return RRC_ERR_SERVER;
	}

	if (type == RR_NET_FRAME_VERSION_REFUSED) {
		return refused(c, body, len);
	}

	if (type != RR_NET_FRAME_SERVER_HELLO ||
	    rr_net_server_hello_version(body, len, &version) != RR_OK ||
	    version > RR_NET_CLIENT_VERSION) {
		return RRC_ERR_PROTOCOL;
	}

	if (version < RR_NET_CLIENT_VERSION_MIN) {
		c->node_versions = (rrc_versions_t) {0, version};
		return RRC_ERR_VERSION;
	}

	if (rr_net_server_hello_decode(body, len, &sh) != RR_OK) {
		return RRC_ERR_PROTOCOL;
	}

	c->version = sh.version;
	c->last_version = sh.last_version;
	c->info.session_id = sh.session_id;
	c->info.max_message_bytes = sh.max_message_bytes;
	c->info.max_frame_bytes = sh.max_frame_bytes;
	c->info.txn_max_bytes = sh.txn_max_bytes;
	c->info.txn_max_messages = sh.txn_max_messages;
	c->info.txn_timeout_ms = sh.txn_timeout_ms;
	c->info.max_in_flight = sh.max_in_flight;
	return RRC_OK;
}

static rrc_status_t handshake(rrc_conn_t *c)
{
	c->ssl = SSL_new(c->ctx);

	if (c->ssl == NULL || SSL_set_fd(c->ssl, c->sock.fd) != 1) {
		ERR_clear_error();
		return RRC_ERR_TLS;
	}

	for (;;) {
		ERR_clear_error();

		int ret = SSL_connect(c->ssl);

		if (ret == 1) {
			break;
		}

		rrc_status_t rc = ssl_fail(c->ssl, ret, RRC_ERR_TLS);

		if (rc != RRC_OK) {
			return rc;
		}
	}

	if (c->server_id != NULL) {
		rrc_status_t rc = rrci_link_check_identity(c);

		if (rc != RRC_OK) {
			return rc;
		}
	}

	return hello(c);
}

rrc_status_t rrci_link_open(rrc_conn_t *c)
{
	rr_status_t st = rr_socket_connect(c->host, c->port, c->timeout_ms, &c->sock);

	if (st != RR_OK) {
		return st == RR_ERR_TIMEOUT ? RRC_ERR_TIMEOUT : RRC_ERR_IO;
	}

	rrc_status_t rc = rr_socket_set_timeout(&c->sock, c->timeout_ms) == RR_OK ? RRC_OK : RRC_ERR_IO;

	if (rc == RRC_OK && c->ctx == NULL) {
		rc = make_ctx(c);
	}

	if (rc == RRC_OK) {
		rc = handshake(c);
	}

	if (rc != RRC_OK) {
		rrci_link_close(c);
	}

	return rc;
}
