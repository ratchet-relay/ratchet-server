/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#include "platform_socket_internal.h"
#include "ratchet/core/macros.h"
#include "ratchet/platform/socket.h"

/* Asks for the most; the kernel clamps it (Linux net.core.somaxconn 4096, macOS 128 by default). */
#define LISTEN_BACKLOG SOMAXCONN

rr_status_t rr_socket_listen(const char *addr, uint16_t port, rr_socket_t *out)
{
	struct addrinfo hints = {0};
	struct addrinfo *res = NULL;
	char service[8];

	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_PASSIVE;
	snprintf(service, sizeof(service), "%u", (unsigned) port);
	out->fd = -1;

	if (getaddrinfo(addr, service, &hints, &res) != 0) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = RR_ERR_IO;

	for (const struct addrinfo *ai = res; ai != NULL && st != RR_OK; ai = ai->ai_next) {
		int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		int on = 1;

		if (fd < 0) {
			continue;
		}

		if (fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 &&
		    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) == 0 &&
		    bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 && listen(fd, LISTEN_BACKLOG) == 0) {
			out->fd = fd;
			st = RR_OK;
		} else {
			int rc = close(fd);

			RR_UNUSED(rc);
		}
	}

	freeaddrinfo(res);
	return st;
}

rr_status_t rr_socket_port(const rr_socket_t *s, uint16_t *out)
{
	struct sockaddr_storage ss;
	socklen_t len = sizeof(ss);

	if (getsockname(s->fd, (struct sockaddr *) &ss, &len) != 0) {
		return RR_ERR_IO;
	}

	if (ss.ss_family == AF_INET) {
		const struct sockaddr_in *in = (const struct sockaddr_in *) &ss;

		*out = ntohs(in->sin_port);
	} else if (ss.ss_family == AF_INET6) {
		const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *) &ss;

		*out = ntohs(in6->sin6_port);
	} else {
		return RR_ERR_INVALID;
	}

	return RR_OK;
}

rr_status_t rr_socket_accept(const rr_socket_t *listener, uint32_t timeout_ms, rr_socket_t *out)
{
	struct pollfd pfd;

	pfd.fd = listener->fd;
	pfd.events = POLLIN;
	pfd.revents = 0;

	int n = poll(&pfd, 1, (int) timeout_ms);

	if (n < 0) {
		return errno == EINTR ? RR_ERR_TIMEOUT : RR_ERR_IO;
	}

	if (n == 0) {
		return RR_ERR_TIMEOUT;
	}

	int fd = accept(listener->fd, NULL, NULL);

	if (fd < 0) {
		return errno == EINTR || errno == EAGAIN || errno == ECONNABORTED ? RR_ERR_TIMEOUT
		                                                                  : RR_ERR_IO;
	}

	rr_status_t st = rr_socket_tune(fd);

	if (st != RR_OK) {
		int rc = close(fd);

		RR_UNUSED(rc);
		return st;
	}

	out->fd = fd;
	return RR_OK;
}
