/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_SOCKET_H
#define RR_SOCKET_H

#include <stdint.h>

#include "ratchet/core/status.h"

/*
 * A connected or listening TCP socket. The caller owns the struct. Blocking mode, TCP_NODELAY on.
 * A thread may call rr_socket_shutdown on a socket that another thread blocks on, which wakes it.
 */
typedef struct rr_socket {
	int fd; /* -1 when closed */
} rr_socket_t;

/* Ignore SIGPIPE for the whole process, so a write to a closed peer returns an error. Call once. */
void rr_socket_init(void);

/* Bind and listen. addr is a numeric or host name address. port 0 picks a free port. */
rr_status_t rr_socket_listen(const char *addr, uint16_t port, rr_socket_t *out);

/* The port a listening socket is bound to. */
rr_status_t rr_socket_port(const rr_socket_t *s, uint16_t *out);

/* Wait up to timeout_ms for a connection. RR_ERR_TIMEOUT when none came. */
rr_status_t rr_socket_accept(const rr_socket_t *listener, uint32_t timeout_ms, rr_socket_t *out);

/* RR_ERR_TIMEOUT when the connection is not up in time, RR_ERR_IO when it is refused. */
rr_status_t rr_socket_connect(const char *host, uint16_t port, uint32_t timeout_ms,
                              rr_socket_t *out);

/* Limit one blocking read or write. 0 means no limit. */
rr_status_t rr_socket_set_timeout(const rr_socket_t *s, uint32_t timeout_ms);

/* Close both directions without releasing the descriptor. Safe from another thread. */
void rr_socket_shutdown(const rr_socket_t *s);

void rr_socket_close(rr_socket_t *s);

#endif
