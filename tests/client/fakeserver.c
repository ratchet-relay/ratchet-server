/* SPDX-License-Identifier: AGPL-3.0-only */

#include "fakeserver.h"

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/frame.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/clock.h"
#include "testport.h"

#define ACCEPT_MS 10000u
#define IO_MS 10000u

typedef struct fs_conn {
	rr_socket_t sock;
	SSL *ssl;
} fs_conn_t;

static void conn_close(fs_conn_t *k)
{
	if (k->ssl != NULL) {
		SSL_free(k->ssl);
		k->ssl = NULL;
	}

	rr_socket_close(&k->sock);
}

static int write_all(fs_conn_t *k, const uint8_t *data, size_t len)
{
	size_t n = 0;

	return k->ssl != NULL && (len == 0 || (SSL_write_ex(k->ssl, data, len, &n) == 1 && n == len))
	           ? 0
			   : 1;
}

static int read_all(fs_conn_t *k, uint8_t *buf, size_t len)
{
	size_t got = 0;

	while (k->ssl != NULL && got < len) {
		size_t n = 0;

		if (SSL_read_ex(k->ssl, buf + got, len - got, &n) != 1) {
			return 1;
		}

		got += n;
	}

	return got == len ? 0 : 1;
}

static int send_frame(fs_conn_t *k, uint8_t type, const uint8_t *body, size_t len)
{
	static const uint8_t none[1];
	uint8_t frame[RR_NET_FRAME_HEADER_BYTES + 4096];

	if (len > sizeof(frame) - RR_NET_FRAME_HEADER_BYTES) {
		return 1;
	}

	size_t n = rr_net_client_frame_build(frame, type, body != NULL ? body : none, len);

	return write_all(k, frame, n);
}

static int expect_frame(fs_conn_t *k, uint8_t type, fs_capture_t *capture)
{
	uint8_t hdr[RR_NET_FRAME_HEADER_BYTES];
	uint8_t body[FS_CAPTURE_BYTES];
	rr_net_frame_header_t fh;

	if (read_all(k, hdr, sizeof(hdr)) != 0 || rr_net_frame_header_decode(hdr, &fh) != RR_OK ||
	    fh.body_len > sizeof(body) || read_all(k, body, fh.body_len) != 0 ||
	    rr_net_frame_check(hdr, body, fh.body_len) != RR_OK || fh.type != type) {
		return 1;
	}

	if (capture != NULL) {
		memcpy(capture->body, body, fh.body_len);
		capture->len = fh.body_len;
	}

	return 0;
}

static int expect_end(fs_conn_t *k)
{
	uint8_t byte;
	size_t n = 0;

	return k->ssl != NULL && SSL_read_ex(k->ssl, &byte, 1, &n) != 1 &&
	               SSL_get_error(k->ssl, 0) == SSL_ERROR_ZERO_RETURN
	           ? 0
			   : 1;
}

/* Accept within wait_ms, run TLS and read the hello. */
static int accept_tls(fs_t *fs, SSL_CTX *ctx, fs_conn_t *k, uint32_t wait_ms)
{
	conn_close(k);

	if (rr_socket_accept(&fs->listener, wait_ms, &k->sock) != RR_OK ||
	    rr_socket_set_timeout(&k->sock, IO_MS) != RR_OK) {
		return 1;
	}

	k->ssl = SSL_new(ctx);

	return k->ssl == NULL || SSL_set_fd(k->ssl, k->sock.fd) != 1 || SSL_accept(k->ssl) != 1 ||
	               expect_frame(k, RR_NET_FRAME_CLIENT_HELLO, NULL) != 0
	           ? 1
			   : 0;
}

static int refuse_one(fs_t *fs, SSL_CTX *ctx, fs_conn_t *k, const fs_step_t *s)
{
	if (accept_tls(fs, ctx, k, ACCEPT_MS) != 0 ||
	    send_frame(k, RR_NET_FRAME_ERROR, s->data, s->len) != 0) {
		return 1;
	}

	conn_close(k);
	return 0;
}

static int refuse_all(fs_t *fs, SSL_CTX *ctx, fs_conn_t *k, const fs_step_t *s)
{
	while (accept_tls(fs, ctx, k, s->ms) == 0) {
		if (send_frame(k, RR_NET_FRAME_ERROR, s->data, s->len) != 0) {
			return 1;
		}

		conn_close(k);
		atomic_fetch_add(&fs->repeats, 1u);
	}

	conn_close(k);
	return 0;
}

static int error_all(fs_t *fs, fs_conn_t *k, const fs_step_t *s)
{
	fs_capture_t cap;
	uint8_t out[RR_NET_ERROR_BYTES];

	while (expect_frame(k, s->type, &cap) == 0) {
		rr_net_error_t e = {cap.len >= 4u ? rr_get_le32(cap.body) : 0,
		                    s->len >= 2u ? rr_get_le16(s->data) : 0};

		rr_net_error_encode(&e, out);

		if (send_frame(k, RR_NET_FRAME_ERROR, out, sizeof(out)) != 0) {
			return 1;
		}

		atomic_fetch_add(&fs->repeats, 1u);
	}

	conn_close(k);
	return 0;
}

static int accept_one(fs_t *fs, SSL_CTX *ctx, fs_conn_t *k)
{
	rr_net_server_hello_t sh = {
	    RR_NET_CLIENT_VERSION, 0, 99, 1u << 20, 1u << 20, 1u << 20, 100, 60000, 16, 0, 0};
	uint8_t out[RR_NET_SERVER_HELLO_BYTES];

	if (accept_tls(fs, ctx, k, ACCEPT_MS) != 0) {
		return 1;
	}

	rr_net_server_hello_encode(&sh, out);
	return send_frame(k, RR_NET_FRAME_SERVER_HELLO, out, sizeof(out));
}

static int run_step(fs_t *fs, SSL_CTX *ctx, fs_conn_t *k, const fs_step_t *s)
{
	switch (s->op) {
		case FS_ACCEPT:
			return accept_one(fs, ctx, k);
		case FS_REFUSE:
			return refuse_one(fs, ctx, k, s);
		case FS_ANSWER:
			return accept_tls(fs, ctx, k, ACCEPT_MS) != 0 ||
			               send_frame(k, s->type, s->data, s->len) != 0
			           ? 1
					   : 0;
		case FS_REFUSE_ALL:
			return refuse_all(fs, ctx, k, s);
		case FS_ERROR_ALL:
			return error_all(fs, k, s);
		case FS_EXPECT:
			return expect_frame(k, s->type, s->capture);
		case FS_SEND:
			return send_frame(k, s->type, s->data, s->len);
		case FS_RAW:
			return write_all(k, s->data, s->len);
		case FS_SLEEP:
			rr_clock_sleep_ms(s->ms);
			return 0;
		case FS_CLOSE:
			conn_close(k);
			return 0;
		case FS_UNLISTEN:
			rr_socket_close(&fs->listener);
			return 0;
		case FS_END:
			return expect_end(k);
		case FS_KEYS:
			return k->ssl != NULL && SSL_key_update(k->ssl, SSL_KEY_UPDATE_NOT_REQUESTED) == 1 &&
			               SSL_do_handshake(k->ssl) == 1
			           ? 0
					   : 1;
	}

	return 1;
}

static void *run(void *arg)
{
	fs_t *fs = arg;
	fs_conn_t k = {{-1}, NULL};
	SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());

	if (ctx != NULL && SSL_CTX_use_certificate_chain_file(ctx, fs->cert) == 1 &&
	    SSL_CTX_use_PrivateKey_file(ctx, fs->key, SSL_FILETYPE_PEM) == 1 &&
	    SSL_CTX_load_verify_locations(ctx, fs->ca, NULL) == 1) {
		SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, NULL);

		for (size_t i = 0; i < fs->count; i++) {
			if (run_step(fs, ctx, &k, &fs->steps[i]) != 0) {
				fprintf(stderr, "fake server: step %zu failed\n", i);
				break;
			}

			atomic_store(&fs->done, i + 1u);
		}
	}

	ERR_clear_error();
	conn_close(&k);
	SSL_CTX_free(ctx);
	return NULL;
}

int fs_listen(fs_t *fs)
{
	memset(fs, 0, sizeof(*fs));
	fs->listener.fd = -1;
	fs->port = rrt_port_reserve();
	return fs->port != 0 && rr_socket_listen("127.0.0.1", fs->port, &fs->listener) == RR_OK ? 0 : 1;
}

int fs_start(fs_t *fs, const char *cert, const char *key, const char *ca, const fs_step_t *steps,
             size_t count)
{
	fs->steps = steps;
	fs->count = count;
	snprintf(fs->cert, sizeof(fs->cert), "%s", cert);
	snprintf(fs->key, sizeof(fs->key), "%s", key);
	snprintf(fs->ca, sizeof(fs->ca), "%s", ca);

	if (rr_thread_create(&fs->thread, run, fs) != RR_OK) {
		rr_socket_close(&fs->listener);
		return 1;
	}

	return 0;
}

int fs_join(fs_t *fs)
{
	void *result = NULL;
	int rc = rr_thread_join(&fs->thread, &result) == RR_OK ? 0 : 1;

	rr_socket_close(&fs->listener);
	return rc == 0 && atomic_load(&fs->done) == fs->count ? 0 : 1;
}
