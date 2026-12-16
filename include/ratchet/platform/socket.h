/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_SOCKET_H
#define RR_SOCKET_H

#include <stdbool.h>
#include <stddef.h>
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

/* A guess: enough for the IPv4 and IPv6 answers of one host name. Further answers are dropped. */
#define RR_SOCKET_ADDRS_MAX 8

/* One resolved address. Holds a system socket address, so no system header is needed here. */
typedef struct rr_socket_addr {
	uint8_t bytes[128];
	uint32_t len;
} rr_socket_addr_t;

typedef struct rr_socket_addrs {
	rr_socket_addr_t addr[RR_SOCKET_ADDRS_MAX];
	size_t n;
} rr_socket_addrs_t;

/* Look up host and port, blocking: a name may take as long as the resolver. RR_ERR_IO for none. */
rr_status_t rr_socket_resolve(const char *host, uint16_t port, rr_socket_addrs_t *out);

/*
 * Start a connect to one address without waiting. *out is non-blocking with TCP_NODELAY on.
 * RR_ERR_IO when the connect failed at once.
 */
rr_status_t rr_socket_connect_start(const rr_socket_addr_t *a, rr_socket_t *out);

/*
 * The state of a started connect: RR_OK with *connected false while it is in progress, true when it
 * is up; RR_ERR_IO when it failed, after which the socket is only good to close.
 */
rr_status_t rr_socket_connect_finish(const rr_socket_t *s, bool *connected);

/* Limit one blocking read or write. 0 means no limit. */
rr_status_t rr_socket_set_timeout(const rr_socket_t *s, uint32_t timeout_ms);

/*
 * Wait up to timeout_ms until a read would not block: data, a close or an error. 0 does not wait.
 * RR_ERR_TIMEOUT when nothing came. A signal does not end the wait.
 */
rr_status_t rr_socket_wait_readable(const rr_socket_t *s, uint32_t timeout_ms);

typedef enum rr_socket_fail {
	RR_SOCKET_FAIL_OTHER = 0,
	RR_SOCKET_FAIL_TIMEOUT = 1,    /* the limit of rr_socket_set_timeout passed */
	RR_SOCKET_FAIL_INTERRUPTED = 2 /* a signal came first: the call may be made again */
} rr_socket_fail_t;

/*
 * Why the last read or write on a socket failed on this thread, also one made by a library on the
 * descriptor. Call it before any other system call.
 */
rr_socket_fail_t rr_socket_fail_reason(void);

/*
 * End the sending side, then read and drop what the peer sends until it closes, for up to
 * timeout_ms. A close after it does not reset the connection, so the peer gets all that was sent.
 * RR_ERR_TIMEOUT when the peer did not close in time. The descriptor stays open.
 */
rr_status_t rr_socket_finish(const rr_socket_t *s, uint32_t timeout_ms);

/* End the sending side: the peer reads a close after what was sent. RR_ERR_IO on a failure. */
rr_status_t rr_socket_shutdown_write(const rr_socket_t *s);

/*
 * On a non-blocking socket, read and drop up to limit bytes that are waiting, without waiting.
 * *eof is set when the peer closed its sending side. RR_ERR_IO on a failure or a reset.
 */
rr_status_t rr_socket_drain(const rr_socket_t *s, size_t limit, bool *eof);

/* Close both directions without releasing the descriptor. Safe from another thread. */
void rr_socket_shutdown(const rr_socket_t *s);

void rr_socket_close(rr_socket_t *s);

#endif
