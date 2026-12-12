/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "platform_socket_internal.h"
#include "ratchet/core/macros.h"
#include "ratchet/platform/socket.h"

_Static_assert(sizeof(struct sockaddr_storage) <= sizeof(((rr_socket_addr_t *) 0)->bytes),
               "rr_socket_addr_t holds any socket address");

static void close_fd(int fd)
{
	int rc = close(fd);

	RR_UNUSED(rc);
}

static rr_status_t set_blocking(int fd, bool on)
{
	int flags = fcntl(fd, F_GETFL, 0);

	if (flags < 0) {
		return RR_ERR_IO;
	}

	flags = on ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK);
	return fcntl(fd, F_SETFL, flags) == 0 ? RR_OK : RR_ERR_IO;
}

rr_status_t rr_socket_resolve(const char *host, uint16_t port, rr_socket_addrs_t *out)
{
	struct addrinfo hints = {0};
	struct addrinfo *res = NULL;
	char service[8];

	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	snprintf(service, sizeof(service), "%u", (unsigned) port);
	out->n = 0;

	if (getaddrinfo(host, service, &hints, &res) != 0) {
		return RR_ERR_IO;
	}

	for (const struct addrinfo *ai = res; ai != NULL && out->n < RR_SOCKET_ADDRS_MAX;
	     ai = ai->ai_next) {
		rr_socket_addr_t *a = &out->addr[out->n];

		if (ai->ai_addrlen == 0 || ai->ai_addrlen > sizeof(a->bytes)) {
			continue;
		}

		memcpy(a->bytes, ai->ai_addr, ai->ai_addrlen);
		a->len = (uint32_t) ai->ai_addrlen;
		out->n++;
	}

	freeaddrinfo(res);
	return out->n > 0 ? RR_OK : RR_ERR_IO;
}

rr_status_t rr_socket_connect_start(const rr_socket_addr_t *a, rr_socket_t *out)
{
	struct sockaddr_storage ss;

	out->fd = -1;

	if (a->len == 0 || a->len > sizeof(ss)) {
		return RR_ERR_INVALID;
	}

	memset(&ss, 0, sizeof(ss));
	memcpy(&ss, a->bytes, a->len);

	int fd = socket(ss.ss_family, SOCK_STREAM, 0);

	if (fd < 0) {
		return RR_ERR_IO;
	}

	rr_status_t st = set_blocking(fd, false);

	if (st == RR_OK) {
		st = rr_socket_tune(fd);
	}

	if (st == RR_OK && connect(fd, (const struct sockaddr *) &ss, (socklen_t) a->len) != 0 &&
	    errno != EINPROGRESS && errno != EINTR) {
		st = RR_ERR_IO;
	}

	if (st != RR_OK) {
		close_fd(fd);
		return st;
	}

	out->fd = fd;
	return RR_OK;
}

rr_status_t rr_socket_connect_finish(const rr_socket_t *s, bool *connected)
{
	int err = 0;
	socklen_t len = sizeof(err);

	*connected = false;

	if (getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
		return RR_ERR_IO;
	}

	struct sockaddr_storage peer;
	socklen_t peer_len = sizeof(peer);

	if (getpeername(s->fd, (struct sockaddr *) &peer, &peer_len) == 0) {
		*connected = true;
		return RR_OK;
	}

	return errno == ENOTCONN ? RR_OK : RR_ERR_IO;
}

static rr_status_t wait_writable(int fd, uint32_t timeout_ms)
{
	struct pollfd pfd;

	pfd.fd = fd;
	pfd.events = POLLOUT;
	pfd.revents = 0;

	int n = poll(&pfd, 1, (int) timeout_ms);

	if (n == 0) {
		return RR_ERR_TIMEOUT;
	}

	return n < 0 ? RR_ERR_IO : RR_OK;
}

static rr_status_t connect_one(const rr_socket_addr_t *a, uint32_t timeout_ms, int *out)
{
	rr_socket_t s;
	bool up = false;
	rr_status_t st = rr_socket_connect_start(a, &s);

	if (st != RR_OK) {
		return st;
	}

	st = rr_socket_connect_finish(&s, &up);

	if (st == RR_OK && !up) {
		st = wait_writable(s.fd, timeout_ms);

		if (st == RR_OK) {
			st = rr_socket_connect_finish(&s, &up);
		}

		if (st == RR_OK && !up) {
			st = RR_ERR_IO;
		}
	}

	if (st == RR_OK) {
		st = set_blocking(s.fd, true);
	}

	if (st != RR_OK) {
		close_fd(s.fd);
		return st;
	}

	*out = s.fd;
	return RR_OK;
}

rr_status_t rr_socket_connect(const char *host, uint16_t port, uint32_t timeout_ms,
                              rr_socket_t *out)
{
	rr_socket_addrs_t addrs;

	out->fd = -1;

	rr_status_t st = rr_socket_resolve(host, port, &addrs);

	if (st != RR_OK) {
		return st;
	}

	for (size_t i = 0; i < addrs.n; i++) {
		st = connect_one(&addrs.addr[i], timeout_ms, &out->fd);

		if (st == RR_OK) {
			break;
		}
	}

	return st;
}
