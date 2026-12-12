/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_EVLOOP_H
#define RR_EVLOOP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/platform/socket.h"

/*
 * Readiness of many sockets in one wait: epoll on Linux, kqueue on macOS. Level-triggered: a socket
 * stays ready until it is read or written. One owner thread calls add, modify, remove and wait; any
 * thread may call wake. Remove a socket before closing it.
 */

#define RR_EVLOOP_READ 1u
#define RR_EVLOOP_WRITE 2u

/*
 * Out only: the socket failed or the peer closed it (macOS also sets it when the peer closed only
 * its sending side). Sure to be reported only while READ or WRITE is wanted: Linux reports it
 * without interest too, macOS does not.
 */
#define RR_EVLOOP_HANGUP 4u

/* The most events one wait returns. */
#define RR_EVLOOP_BATCH_MAX 64u

typedef struct rr_evloop {
	int fd;      /* -1 when closed */
	int wake_fd; /* -1 when the loop needs none (macOS) */
} rr_evloop_t;

typedef struct rr_evloop_event {
	void *token;     /* as given to add or modify */
	uint32_t events; /* RR_EVLOOP_READ, RR_EVLOOP_WRITE, RR_EVLOOP_HANGUP */
} rr_evloop_event_t;

rr_status_t rr_evloop_create(rr_evloop_t *l);
void rr_evloop_destroy(rr_evloop_t *l);

/* interest is RR_EVLOOP_READ, RR_EVLOOP_WRITE, both or 0, which keeps the socket with no events. */
rr_status_t rr_evloop_add(const rr_evloop_t *l, const rr_socket_t *s, uint32_t interest,
                          void *token);
rr_status_t rr_evloop_modify(const rr_evloop_t *l, const rr_socket_t *s, uint32_t interest,
                             void *token);
rr_status_t rr_evloop_remove(const rr_evloop_t *l, const rr_socket_t *s);

/*
 * Wait up to timeout_ms for ready sockets or a wake. Fills at most cap events (cap 1 to
 * RR_EVLOOP_BATCH_MAX, more counts as the maximum); the rest are reported by the next wait. A
 * socket may appear twice in one wait (kqueue reports reading and writing apart). *woken is true
 * when wake was called since the last wait that reported it. A signal ends the wait with *n 0 and
 * RR_OK.
 */
rr_status_t rr_evloop_wait(const rr_evloop_t *l, uint32_t timeout_ms, rr_evloop_event_t *events,
                           size_t cap, size_t *n, bool *woken);

/* End the current or the next wait. Many wakes before it count as one. */
void rr_evloop_wake(const rr_evloop_t *l);

#endif
