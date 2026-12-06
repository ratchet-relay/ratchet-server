/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_WAKEUP_H
#define RR_WAKEUP_H

#include <stdbool.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/platform/socket.h"

/*
 * Lets one thread wake another that waits in rr_socket_wait. Signal is safe from any thread. Only
 * the waiting thread calls drain and wait.
 */
typedef struct rr_wakeup {
	int rd;
	int wr;
} rr_wakeup_t;

rr_status_t rr_wakeup_create(rr_wakeup_t *w);
void rr_wakeup_destroy(rr_wakeup_t *w);
void rr_wakeup_signal(const rr_wakeup_t *w);
void rr_wakeup_drain(const rr_wakeup_t *w);

typedef struct rr_wait_result {
	bool readable;
	bool writable;
	bool woken;
	bool hangup; /* the socket failed or the peer closed it */
} rr_wait_result_t;

/*
 * Wait for the socket to be readable or writable (as asked), a wake-up, or the timeout. w may be
 * NULL when nobody wakes the thread.
 */
rr_status_t rr_socket_wait(const rr_socket_t *s, const rr_wakeup_t *w, bool want_read,
                           bool want_write, uint32_t timeout_ms, rr_wait_result_t *out);

/* Switch a socket between blocking and non-blocking mode. */
rr_status_t rr_socket_set_nonblocking(const rr_socket_t *s, bool on);

#endif
