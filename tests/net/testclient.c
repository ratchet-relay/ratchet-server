/* SPDX-License-Identifier: AGPL-3.0-only */

#include "testclient.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <openssl/err.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "ratchet/core/mem.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/frame.h"
#include "ratchet/platform/clock.h"

/* err is SSL_get_error of the failed read, sys the errno right after it. */
static rrt_recv_why_t read_failure(int err, int sys)
{
	if (err == SSL_ERROR_ZERO_RETURN) {
		return RRT_RECV_CLOSED;
	}

	if (err == SSL_ERROR_WANT_READ || sys == EAGAIN || sys == EWOULDBLOCK) {
		return RRT_RECV_TIMEOUT;
	}

	if (sys == ECONNRESET || sys == EPIPE) {
		return RRT_RECV_RESET;
	}

	if ((err == SSL_ERROR_SYSCALL && sys == 0) ||
	    (err == SSL_ERROR_SSL &&
	     ERR_GET_REASON(ERR_peek_error()) == SSL_R_UNEXPECTED_EOF_WHILE_READING)) {
		return RRT_RECV_EOF;
	}

	return RRT_RECV_ERROR;
}

static int read_all(rrt_client_t *c, uint8_t *buf, size_t len)
{
	size_t got = 0;

	while (got < len) {
		size_t n = 0;

		errno = 0;

		int rc = SSL_read_ex(c->ssl, buf + got, len - got, &n);

		if (rc != 1) {
			int sys = errno;

			c->recv_why = read_failure(SSL_get_error(c->ssl, rc), sys);
			c->recv_errno = c->recv_why == RRT_RECV_ERROR ? sys : 0;
			ERR_clear_error();
			return -1;
		}

		got += n;
		c->recv_got += n;
	}

	return 0;
}

int rrt_client_open(rrt_client_t *c, uint16_t port, const char *cert, const char *key,
                    const char *ca)
{
	struct sockaddr_in addr;
	struct timeval tv = {5, 0};

	memset(c, 0, sizeof(*c));
	c->fd = -1;
	c->ctx = SSL_CTX_new(TLS_client_method());

	if (c->ctx == NULL || SSL_CTX_set_min_proto_version(c->ctx, TLS1_3_VERSION) != 1 ||
	    (cert != NULL && SSL_CTX_use_certificate_chain_file(c->ctx, cert) != 1) ||
	    (cert != NULL && SSL_CTX_use_PrivateKey_file(c->ctx, key, SSL_FILETYPE_PEM) != 1) ||
	    SSL_CTX_load_verify_locations(c->ctx, ca, NULL) != 1) {
		ERR_clear_error();
		rrt_client_close(c);
		return -1;
	}

	SSL_CTX_set_verify(c->ctx, SSL_VERIFY_PEER, NULL);
	c->fd = socket(AF_INET, SOCK_STREAM, 0);
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);

	if (inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1 || c->fd < 0 ||
	    connect(c->fd, (struct sockaddr *) &addr, sizeof(addr)) != 0 ||
	    setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0 ||
	    setsockopt(c->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0) {
		rrt_client_close(c);
		return -1;
	}

	c->timeout_ms = 5000;
	c->ssl = SSL_new(c->ctx);

	if (c->ssl == NULL || SSL_set_fd(c->ssl, c->fd) != 1 || SSL_connect(c->ssl) != 1) {
		ERR_clear_error();
		rrt_client_close(c);
		return -1;
	}

	return 0;
}

int rrt_client_send(rrt_client_t *c, const uint8_t *data, size_t len)
{
	size_t sent = 0;

	while (sent < len) {
		size_t n = 0;

		if (SSL_write_ex(c->ssl, data + sent, len - sent, &n) != 1) {
			ERR_clear_error();
			return -1;
		}

		sent += n;
	}

	return 0;
}

int rrt_client_send_frame(rrt_client_t *c, uint8_t type, const uint8_t *body, size_t len)
{
	if (len > RR_NET_CLIENT_BODY_MAX) {
		return -1;
	}

	uint8_t *frame = rr_alloc(RR_MEM_MISC, RR_NET_FRAME_HEADER_BYTES + len);

	if (frame == NULL) {
		return -1;
	}

	size_t n = rr_net_client_frame_build(frame, type, body, len);
	int rc = rrt_client_send(c, frame, n);

	rr_free(frame);
	return rc;
}

int rrt_client_recv_frame(rrt_client_t *c, uint8_t *type, uint8_t *body, size_t cap, size_t *len)
{
	uint8_t hdr[RR_NET_FRAME_HEADER_BYTES];
	rr_net_frame_header_t fh;
	uint64_t start = 0;
	uint64_t end = 0;

	c->recv_why = RRT_RECV_OK;
	c->recv_errno = 0;
	c->recv_got = 0;
	c->recv_ms = 0;

	if (rr_clock_monotonic_us(&start) != RR_OK) {
		return -1;
	}

	if (read_all(c, hdr, sizeof(hdr)) != 0 || rr_net_frame_header_decode(hdr, &fh) != RR_OK ||
	    fh.body_len > cap || read_all(c, body, fh.body_len) != 0 ||
	    rr_net_frame_check(hdr, body, fh.body_len) != RR_OK) {
		if (c->recv_why == RRT_RECV_OK) {
			c->recv_why = RRT_RECV_BAD_FRAME;
		}

		if (rr_clock_monotonic_us(&end) == RR_OK && end > start) {
			c->recv_ms = (end - start) / 1000u;
		}

		return -1;
	}

	*type = fh.type;
	*len = fh.body_len;
	return 0;
}

const char *rrt_client_recv_why(const rrt_client_t *c)
{
	switch (c->recv_why) {
		case RRT_RECV_OK:
			return "no failure";
		case RRT_RECV_TIMEOUT:
			return "timeout";
		case RRT_RECV_CLOSED:
			return "closed by the peer (close_notify)";
		case RRT_RECV_EOF:
			return "closed by the peer (TCP EOF, no close_notify)";
		case RRT_RECV_RESET:
			return "reset by the peer";
		case RRT_RECV_ERROR:
			return "TLS or socket error";
		case RRT_RECV_BAD_FRAME:
			return "bad frame";
	}

	return "unknown";
}

int rrt_client_set_timeout(rrt_client_t *c, unsigned seconds)
{
	struct timeval tv = {(time_t) seconds, 0};

	if (setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
		return -1;
	}

	c->timeout_ms = seconds * 1000u;
	return 0;
}

void rrt_client_close(rrt_client_t *c)
{
	if (c->ssl != NULL) {
		SSL_free(c->ssl);
	}

	if (c->fd >= 0) {
		close(c->fd);
	}

	SSL_CTX_free(c->ctx);
	memset(c, 0, sizeof(*c));
	c->fd = -1;
}

static const uint8_t stall_head[5] = {0x16, 0x03, 0x03, 0x40, 0x00};

int rrt_raw_stall(uint16_t port)
{
	struct sockaddr_in sa;
	int fd = socket(AF_INET, SOCK_STREAM, 0);

	if (fd < 0) {
		return -1;
	}

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);

	if (inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr) != 1 ||
	    connect(fd, (struct sockaddr *) &sa, sizeof(sa)) != 0 ||
	    write(fd, stall_head, sizeof(stall_head)) != (ssize_t) sizeof(stall_head)) {
		close(fd);
		return -1;
	}

	return fd;
}

long rrt_raw_hold(int fd, bool trickle, long limit_ms)
{
	const uint8_t *head = stall_head;
	uint64_t start = 0;

	if (rr_clock_monotonic_us(&start) != RR_OK) {
		return -1;
	}

	if (trickle && write(fd, head, sizeof(stall_head)) != (ssize_t) sizeof(stall_head)) {
		return 0;
	}

	uint64_t next = start;

	for (;;) {
		uint64_t now = 0;

		if (rr_clock_monotonic_us(&now) != RR_OK) {
			return -1;
		}

		long ms = (long) ((now - start) / 1000u);

		if (ms >= limit_ms) {
			return -1;
		}

		if (trickle && now >= next) {
			uint8_t zero = 0;

			if (write(fd, &zero, 1) != 1) {
				return ms;
			}

			next += 200000u;
		}

		struct pollfd p = {fd, POLLIN, 0};

		if (poll(&p, 1, 20) > 0) {
			uint8_t buf[512];

			if (read(fd, buf, sizeof(buf)) <= 0) {
				return ms;
			}
		}
	}
}
