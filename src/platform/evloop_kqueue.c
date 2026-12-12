/* SPDX-License-Identifier: Apache-2.0 */

#if defined(__APPLE__)

#include <errno.h>
#include <fcntl.h>
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>

#include "ratchet/core/macros.h"
#include "ratchet/platform/evloop.h"

#define WAKE_IDENT 0

rr_status_t rr_evloop_create(rr_evloop_t *l)
{
	l->fd = -1;
	l->wake_fd = -1;

	int kq = kqueue();

	if (kq < 0) {
		return RR_ERR_IO;
	}

	struct kevent ch;

	EV_SET(&ch, WAKE_IDENT, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);

	if (fcntl(kq, F_SETFD, FD_CLOEXEC) != 0 || kevent(kq, &ch, 1, NULL, 0, NULL) != 0) {
		int rc = close(kq);

		RR_UNUSED(rc);
		return RR_ERR_IO;
	}

	l->fd = kq;
	return RR_OK;
}

void rr_evloop_destroy(rr_evloop_t *l)
{
	if (l->fd >= 0) {
		int rc = close(l->fd);

		RR_UNUSED(rc);
	}

	l->fd = -1;
	l->wake_fd = -1;
}

/* Both filters stay registered; interest enables or disables each, and EV_ADD updates the token. */
static rr_status_t set_filters(const rr_evloop_t *l, const rr_socket_t *s, uint32_t interest,
                               void *token)
{
	struct kevent ch[2];
	uint16_t rd = (interest & RR_EVLOOP_READ) != 0 ? EV_ENABLE : EV_DISABLE;
	uint16_t wr = (interest & RR_EVLOOP_WRITE) != 0 ? EV_ENABLE : EV_DISABLE;

	EV_SET(&ch[0], (uintptr_t) s->fd, EVFILT_READ, EV_ADD | rd, 0, 0, token);
	EV_SET(&ch[1], (uintptr_t) s->fd, EVFILT_WRITE, EV_ADD | wr, 0, 0, token);
	return kevent(l->fd, ch, 2, NULL, 0, NULL) == 0 ? RR_OK : RR_ERR_IO;
}

rr_status_t rr_evloop_add(const rr_evloop_t *l, const rr_socket_t *s, uint32_t interest,
                          void *token)
{
	return set_filters(l, s, interest, token);
}

rr_status_t rr_evloop_modify(const rr_evloop_t *l, const rr_socket_t *s, uint32_t interest,
                             void *token)
{
	return set_filters(l, s, interest, token);
}

rr_status_t rr_evloop_remove(const rr_evloop_t *l, const rr_socket_t *s)
{
	struct kevent ch[2];

	EV_SET(&ch[0], (uintptr_t) s->fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
	EV_SET(&ch[1], (uintptr_t) s->fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
	return kevent(l->fd, ch, 2, NULL, 0, NULL) == 0 ? RR_OK : RR_ERR_IO;
}

rr_status_t rr_evloop_wait(const rr_evloop_t *l, uint32_t timeout_ms, rr_evloop_event_t *events,
                           size_t cap, size_t *n, bool *woken)
{
	struct kevent ev[RR_EVLOOP_BATCH_MAX];
	struct timespec ts;

	*n = 0;
	*woken = false;

	if (cap == 0) {
		return RR_ERR_INVALID;
	}

	if (cap > RR_EVLOOP_BATCH_MAX) {
		cap = RR_EVLOOP_BATCH_MAX;
	}

	ts.tv_sec = (time_t) (timeout_ms / 1000u);
	ts.tv_nsec = (long) (timeout_ms % 1000u) * 1000000L;

	int got = kevent(l->fd, NULL, 0, ev, (int) cap, &ts);

	if (got < 0) {
		return errno == EINTR ? RR_OK : RR_ERR_IO;
	}

	for (int i = 0; i < got; i++) {
		if (ev[i].filter == EVFILT_USER) {
			*woken = true;
			continue;
		}

		uint32_t e = ev[i].filter == EVFILT_READ ? RR_EVLOOP_READ : RR_EVLOOP_WRITE;

		if ((ev[i].flags & (EV_EOF | EV_ERROR)) != 0) {
			e |= RR_EVLOOP_HANGUP;
		}

		events[*n].token = ev[i].udata;
		events[*n].events = e;
		(*n)++;
	}

	return RR_OK;
}

void rr_evloop_wake(const rr_evloop_t *l)
{
	struct kevent ch;

	EV_SET(&ch, WAKE_IDENT, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);

	int rc = kevent(l->fd, &ch, 1, NULL, 0, NULL);

	/* Fails only on a closed loop, which has nobody to wake. */
	RR_UNUSED(rc);
}

#else

_Static_assert(1, "evloop_kqueue.c is built on macOS only");

#endif
