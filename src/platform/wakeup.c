/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include "ratchet/core/macros.h"
#include "ratchet/platform/wakeup.h"

static rr_status_t set_nonblocking_fd(int fd, bool on)
{
	int flags = fcntl(fd, F_GETFL, 0);

	if (flags < 0) {
		return RR_ERR_IO;
	}

	flags = on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
	return fcntl(fd, F_SETFL, flags) == 0 ? RR_OK : RR_ERR_IO;
}

rr_status_t rr_wakeup_create(rr_wakeup_t *w)
{
	int fds[2];

	w->rd = -1;
	w->wr = -1;

	if (pipe(fds) != 0) {
		return RR_ERR_IO;
	}

	if (set_nonblocking_fd(fds[0], true) != RR_OK || set_nonblocking_fd(fds[1], true) != RR_OK ||
	    fcntl(fds[0], F_SETFD, FD_CLOEXEC) != 0 || fcntl(fds[1], F_SETFD, FD_CLOEXEC) != 0) {
		int rc = close(fds[0]);

		RR_UNUSED(rc);
		rc = close(fds[1]);
		RR_UNUSED(rc);
		return RR_ERR_IO;
	}

	w->rd = fds[0];
	w->wr = fds[1];
	return RR_OK;
}

void rr_wakeup_destroy(rr_wakeup_t *w)
{
	int rc;

	if (w->rd >= 0) {
		rc = close(w->rd);
		RR_UNUSED(rc);
	}

	if (w->wr >= 0) {
		rc = close(w->wr);
		RR_UNUSED(rc);
	}

	w->rd = -1;
	w->wr = -1;
}

void rr_wakeup_signal(const rr_wakeup_t *w)
{
	const char b = 1;
	ssize_t n = write(w->wr, &b, 1);

	/* A full pipe already holds a wake-up. */
	RR_UNUSED(n);
}

void rr_wakeup_drain(const rr_wakeup_t *w)
{
	char buf[64];

	while (read(w->rd, buf, sizeof(buf)) > 0) {
	}
}

rr_status_t rr_socket_set_nonblocking(const rr_socket_t *s, bool on)
{
	return set_nonblocking_fd(s->fd, on);
}

rr_status_t rr_socket_wait(const rr_socket_t *s, const rr_wakeup_t *w, bool want_read,
                           bool want_write, uint32_t timeout_ms, rr_wait_result_t *out)
{
	struct pollfd pfd[2];

	pfd[0].fd = s->fd;
	pfd[0].events = (short) ((want_read ? POLLIN : 0) | (want_write ? POLLOUT : 0));
	pfd[0].revents = 0;
	pfd[1].fd = w != NULL ? w->rd : -1;
	pfd[1].events = POLLIN;
	pfd[1].revents = 0;
	out->readable = out->writable = out->woken = out->hangup = false;

	int n = poll(pfd, 2, (int) timeout_ms);

	if (n < 0) {
		return errno == EINTR ? RR_OK : RR_ERR_IO;
	}

	out->readable = (pfd[0].revents & POLLIN) != 0;
	out->writable = (pfd[0].revents & POLLOUT) != 0;
	out->hangup = (pfd[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0;
	out->woken = (pfd[1].revents & POLLIN) != 0;
	return RR_OK;
}
