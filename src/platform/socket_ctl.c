/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "platform_socket_internal.h"
#include "ratchet/core/macros.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/socket.h"

void rr_socket_init(void)
{
	void (*prev)(int) = signal(SIGPIPE, SIG_IGN);

	RR_UNUSED(prev);
}

rr_status_t rr_socket_tune(int fd)
{
	int on = 1;

	if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)) != 0) {
		return RR_ERR_IO;
	}

#ifdef SO_NOSIGPIPE
	if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on)) != 0) {
		return RR_ERR_IO;
	}
#endif

	return RR_OK;
}

rr_status_t rr_socket_set_timeout(const rr_socket_t *s, uint32_t timeout_ms)
{
	struct timeval tv;

	tv.tv_sec = (time_t) (timeout_ms / 1000u);
	tv.tv_usec = (suseconds_t) ((timeout_ms % 1000u) * 1000u);

	if (setsockopt(s->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0 ||
	    setsockopt(s->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0) {
		return RR_ERR_IO;
	}

	return RR_OK;
}

rr_status_t rr_socket_wait_readable(const rr_socket_t *s, uint32_t timeout_ms)
{
	uint64_t start = 0;
	uint64_t now = 0;

	if (rr_clock_monotonic_us(&start) != RR_OK) {
		return RR_ERR_IO;
	}

	now = start;

	for (;;) {
		uint64_t spent_ms = (now - start) / 1000u;
		uint64_t left_ms = spent_ms < timeout_ms ? timeout_ms - spent_ms : 0;
		struct pollfd p = {s->fd, POLLIN, 0};
		int rc = poll(&p, 1, left_ms < INT_MAX ? (int) left_ms : INT_MAX);

		if (rc > 0) {
			return RR_OK;
		}

		if (rc == 0) {
			return RR_ERR_TIMEOUT;
		}

		if (errno != EINTR || rr_clock_monotonic_us(&now) != RR_OK) {
			return RR_ERR_IO;
		}
	}
}

rr_socket_fail_t rr_socket_fail_reason(void)
{
	if (errno == EAGAIN || errno == EWOULDBLOCK) {
		return RR_SOCKET_FAIL_TIMEOUT;
	}

	return errno == EINTR ? RR_SOCKET_FAIL_INTERRUPTED : RR_SOCKET_FAIL_OTHER;
}

rr_status_t rr_socket_finish(const rr_socket_t *s, uint32_t timeout_ms)
{
	uint8_t dropped[4096];
	uint64_t start = 0;
	uint64_t now = 0;

	if (s->fd < 0 || shutdown(s->fd, SHUT_WR) != 0 || rr_clock_monotonic_us(&start) != RR_OK) {
		return RR_ERR_IO;
	}

	now = start;

	for (;;) {
		uint64_t spent_ms = (now - start) / 1000u;

		if (spent_ms >= timeout_ms) {
			return RR_ERR_TIMEOUT;
		}

		rr_status_t st = rr_socket_wait_readable(s, (uint32_t) (timeout_ms - spent_ms));

		if (st != RR_OK) {
			return st;
		}

		ssize_t n = recv(s->fd, dropped, sizeof(dropped), 0);

		if (n == 0) {
			return RR_OK;
		}

		if ((n < 0 && errno != EINTR) || rr_clock_monotonic_us(&now) != RR_OK) {
			return RR_ERR_IO;
		}
	}
}

rr_status_t rr_socket_shutdown_write(const rr_socket_t *s)
{
	if (s->fd < 0 || shutdown(s->fd, SHUT_WR) != 0) {
		return RR_ERR_IO;
	}

	return RR_OK;
}

rr_status_t rr_socket_drain(const rr_socket_t *s, size_t limit, bool *eof)
{
	uint8_t dropped[4096];
	size_t done = 0;

	*eof = false;

	while (done < limit) {
		size_t want = limit - done < sizeof(dropped) ? limit - done : sizeof(dropped);
		ssize_t n = recv(s->fd, dropped, want, 0);

		if (n == 0) {
			*eof = true;
			return RR_OK;
		}

		if (n > 0) {
			done += (size_t) n;
		} else if (errno == EAGAIN || errno == EWOULDBLOCK) {
			return RR_OK;
		} else if (errno != EINTR) {
			return RR_ERR_IO;
		}
	}

	return RR_OK;
}

void rr_socket_shutdown(const rr_socket_t *s)
{
	if (s->fd >= 0) {
		int rc = shutdown(s->fd, SHUT_RDWR);

		RR_UNUSED(rc);
	}
}

void rr_socket_close(rr_socket_t *s)
{
	if (s->fd >= 0) {
		int rc = close(s->fd);

		RR_UNUSED(rc);
		s->fd = -1;
	}
}
