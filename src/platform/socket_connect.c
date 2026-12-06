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

static void close_fd(int fd)
{
	int rc = close(fd);

	RR_UNUSED(rc);
}

/* Wait for a non-blocking connect to finish. */
static rr_status_t finish_connect(int fd, uint32_t timeout_ms)
{
	struct pollfd pfd;

	pfd.fd = fd;
	pfd.events = POLLOUT;
	pfd.revents = 0;

	int n = poll(&pfd, 1, (int) timeout_ms);

	if (n == 0) {
		return RR_ERR_TIMEOUT;
	}

	if (n < 0) {
		return RR_ERR_IO;
	}

	int err = 0;
	socklen_t len = sizeof(err);

	if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
		return RR_ERR_IO;
	}

	return RR_OK;
}

static rr_status_t connect_one(const struct addrinfo *ai, uint32_t timeout_ms, int *out)
{
	int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
	int flags;

	if (fd < 0) {
		return RR_ERR_IO;
	}

	flags = fcntl(fd, F_GETFL, 0);

	if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
		close_fd(fd);
		return RR_ERR_IO;
	}

	rr_status_t st = RR_OK;

	if (connect(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
		st = errno == EINPROGRESS ? finish_connect(fd, timeout_ms) : RR_ERR_IO;
	}

	if (st == RR_OK && fcntl(fd, F_SETFL, flags) != 0) {
		st = RR_ERR_IO;
	}

	if (st == RR_OK) {
		st = rr_socket_tune(fd);
	}

	if (st != RR_OK) {
		close_fd(fd);
		return st;
	}

	*out = fd;
	return RR_OK;
}

rr_status_t rr_socket_connect(const char *host, uint16_t port, uint32_t timeout_ms,
                              rr_socket_t *out)
{
	struct addrinfo hints = {0};
	struct addrinfo *res = NULL;
	char service[8];

	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	snprintf(service, sizeof(service), "%u", (unsigned) port);
	out->fd = -1;

	if (getaddrinfo(host, service, &hints, &res) != 0) {
		return RR_ERR_IO;
	}

	rr_status_t st = RR_ERR_IO;

	for (const struct addrinfo *ai = res; ai != NULL && st != RR_OK; ai = ai->ai_next) {
		st = connect_one(ai, timeout_ms, &out->fd);
	}

	freeaddrinfo(res);
	return st;
}
