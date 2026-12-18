/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RRT_TESTCLIENT_H
#define RRT_TESTCLIENT_H

#include <openssl/ssl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Why the last rrt_client_recv_frame failed. */
typedef enum rrt_recv_why {
	RRT_RECV_OK = 0,
	RRT_RECV_TIMEOUT,   /* the read timeout passed */
	RRT_RECV_CLOSED,    /* the peer sent close_notify */
	RRT_RECV_EOF,       /* the peer closed TCP without close_notify */
	RRT_RECV_RESET,     /* the peer reset the connection */
	RRT_RECV_ERROR,     /* another TLS or socket error */
	RRT_RECV_BAD_FRAME, /* a bad header, a body above the cap or a bad CRC */
} rrt_recv_why_t;

/* A blocking TLS 1.3 client for tests. Reads and writes give up after 5 seconds. */
typedef struct rrt_client {
	int fd;
	SSL_CTX *ctx;
	SSL *ssl;
	unsigned timeout_ms; /* the read timeout */
	rrt_recv_why_t recv_why;
	int recv_errno;   /* errno of an RRT_RECV_ERROR, else 0 */
	size_t recv_got;  /* bytes of the failed frame read before the failure */
	uint64_t recv_ms; /* how long the failed read waited */
} rrt_client_t;

/* Connect and run the TLS handshake, with no client certificate when cert is NULL. 0 on success. */
int rrt_client_open(rrt_client_t *c, uint16_t port, const char *cert, const char *key,
                    const char *ca);

/* Send raw bytes. Returns 0 on success. */
int rrt_client_send(rrt_client_t *c, const uint8_t *data, size_t len);

/* Send one frame: header and body. Returns 0 on success. */
int rrt_client_send_frame(rrt_client_t *c, uint8_t type, const uint8_t *body, size_t len);

/*
 * Read one frame. Returns 0 on success, -1 when the connection is closed, fails or times out.
 * The frame CRC is checked: a bad one is -1. On -1, recv_why, recv_got and recv_ms say why.
 */
int rrt_client_recv_frame(rrt_client_t *c, uint8_t *type, uint8_t *body, size_t cap, size_t *len);

/* The name of c->recv_why, as "timeout" or "closed by the peer (close_notify)". */
const char *rrt_client_recv_why(const rrt_client_t *c);

void rrt_client_close(rrt_client_t *c);

/* Change the read timeout of an open client. The default is 5 seconds. */
int rrt_client_set_timeout(rrt_client_t *c, unsigned seconds);

/*
 * Hold a raw TCP connection open and drop what the peer sends until the peer closes it. trickle
 * sends a TLS record header that announces 16 KB, then one byte every 200 ms. Returns the
 * milliseconds until the close, or -1 when it was still open after limit_ms.
 */
long rrt_raw_hold(int fd, bool trickle, long limit_ms);

/*
 * Open a raw TCP connection to 127.0.0.1:port and send only a TLS record header that announces
 * 16 KB, so the handshake of the server stalls. Returns the descriptor, or -1.
 */
int rrt_raw_stall(uint16_t port);

#endif
