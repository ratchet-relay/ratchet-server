/* SPDX-License-Identifier: Apache-2.0 */

#ifdef __linux__

#include <errno.h>
#include <limits.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include "ratchet/core/macros.h"
#include "ratchet/platform/evloop.h"

/* Marks the wake descriptor among the tokens; no caller token can have this address. */
static const char wake_mark;

static void close_fd(int fd)
{
	int rc = close(fd);

	RR_UNUSED(rc);
}

rr_status_t rr_evloop_create(rr_evloop_t *l)
{
	l->fd = -1;
	l->wake_fd = -1;

	int fd = epoll_create1(EPOLL_CLOEXEC);

	if (fd < 0) {
		return RR_ERR_IO;
	}

	int wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

	if (wake_fd < 0) {
		close_fd(fd);
		return RR_ERR_IO;
	}

	struct epoll_event ev;

	memset(&ev, 0, sizeof(ev));
	ev.events = EPOLLIN;
	ev.data.u64 = (uint64_t) (uintptr_t) &wake_mark;

	if (epoll_ctl(fd, EPOLL_CTL_ADD, wake_fd, &ev) != 0) {
		close_fd(wake_fd);
		close_fd(fd);
		return RR_ERR_IO;
	}

	l->fd = fd;
	l->wake_fd = wake_fd;
	return RR_OK;
}

void rr_evloop_destroy(rr_evloop_t *l)
{
	if (l->wake_fd >= 0) {
		close_fd(l->wake_fd);
	}

	if (l->fd >= 0) {
		close_fd(l->fd);
	}

	l->fd = -1;
	l->wake_fd = -1;
}

static rr_status_t control(const rr_evloop_t *l, int op, const rr_socket_t *s, uint32_t interest,
                           void *token)
{
	struct epoll_event ev;

	memset(&ev, 0, sizeof(ev));
	ev.events = ((interest & RR_EVLOOP_READ) != 0 ? (uint32_t) EPOLLIN : 0u) |
	            ((interest & RR_EVLOOP_WRITE) != 0 ? (uint32_t) EPOLLOUT : 0u);
	ev.data.u64 = (uint64_t) (uintptr_t) token;
	return epoll_ctl(l->fd, op, s->fd, &ev) == 0 ? RR_OK : RR_ERR_IO;
}

rr_status_t rr_evloop_add(const rr_evloop_t *l, const rr_socket_t *s, uint32_t interest,
                          void *token)
{
	return control(l, EPOLL_CTL_ADD, s, interest, token);
}

rr_status_t rr_evloop_modify(const rr_evloop_t *l, const rr_socket_t *s, uint32_t interest,
                             void *token)
{
	return control(l, EPOLL_CTL_MOD, s, interest, token);
}

rr_status_t rr_evloop_remove(const rr_evloop_t *l, const rr_socket_t *s)
{
	return control(l, EPOLL_CTL_DEL, s, 0, NULL);
}

rr_status_t rr_evloop_wait(const rr_evloop_t *l, uint32_t timeout_ms, rr_evloop_event_t *events,
                           size_t cap, size_t *n, bool *woken)
{
	struct epoll_event ev[RR_EVLOOP_BATCH_MAX];

	*n = 0;
	*woken = false;

	if (cap == 0) {
		return RR_ERR_INVALID;
	}

	if (cap > RR_EVLOOP_BATCH_MAX) {
		cap = RR_EVLOOP_BATCH_MAX;
	}

	int got = epoll_wait(l->fd, ev, (int) cap, timeout_ms > INT_MAX ? INT_MAX : (int) timeout_ms);

	if (got < 0) {
		return errno == EINTR ? RR_OK : RR_ERR_IO;
	}

	for (int i = 0; i < got; i++) {
		if (ev[i].data.u64 == (uint64_t) (uintptr_t) &wake_mark) {
			uint64_t count = 0;
			ssize_t rc = read(l->wake_fd, &count, sizeof(count));

			RR_UNUSED(rc);
			*woken = true;
			continue;
		}

		uint32_t e = 0;

		if ((ev[i].events & EPOLLIN) != 0) {
			e |= RR_EVLOOP_READ;
		}

		if ((ev[i].events & EPOLLOUT) != 0) {
			e |= RR_EVLOOP_WRITE;
		}

		if ((ev[i].events & (EPOLLERR | EPOLLHUP)) != 0) {
			e |= RR_EVLOOP_HANGUP;
		}

		events[*n].token = (void *) (uintptr_t) ev[i].data.u64;
		events[*n].events = e;
		(*n)++;
	}

	return RR_OK;
}

void rr_evloop_wake(const rr_evloop_t *l)
{
	const uint64_t one = 1;
	ssize_t rc = write(l->wake_fd, &one, sizeof(one));

	/* A full counter already holds a wake. */
	RR_UNUSED(rc);
}

#else

_Static_assert(1, "evloop_epoll.c is built on Linux only");

#endif
