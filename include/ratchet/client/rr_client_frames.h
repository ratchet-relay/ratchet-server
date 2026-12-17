/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_CLIENT_FRAMES_H
#define RR_CLIENT_FRAMES_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/client/rr_client.h"

/*
 * rr_bench only: raw client frames over a connection that rrc_connect opened, for requests that
 * do not wait for their replies. Not installed and not in librr_client: rr_bench links the client
 * statically. The frame layouts are in ratchet/net/protocol.h. One thread uses a connection.
 */

/* A receive buffer that grows to the largest body read. Zero it to start. */
typedef struct rrcf_buf {
	uint8_t *data;
	size_t cap;
} rrcf_buf_t;

void rrcf_buf_free(rrcf_buf_t *b);

/* The request id for the next request of the connection. */
uint32_t rrcf_next_id(rrc_conn_t *c);

/* Send one frame. Blocks until it is written. RRC_ERR_PENDING while publishes are unanswered. */
rrc_status_t rrcf_send(rrc_conn_t *c, uint8_t type, const uint8_t *body, size_t len);

/*
 * Wait up to wait_ms for a frame to start, then read it whole into buf. RRC_OK with *type 0 when
 * none started. A PING is answered and skipped. RRC_ERR_PENDING while sent publishes are
 * unanswered: their answers are for rrc_publish_poll.
 */
rrc_status_t rrcf_recv_wait(rrc_conn_t *c, uint32_t wait_ms, rrcf_buf_t *buf, uint8_t *type,
                            size_t *len);

/*
 * Send a request and read its reply, following a REDIRECT to the leader, as the library's own
 * calls do. RRC_ERR_SERVER with the code in rrc_last_server_error for an ERROR.
 */
rrc_status_t rrcf_request(rrc_conn_t *c, uint8_t type, const uint8_t *body, size_t len,
                          uint8_t reply_type, uint8_t *reply, size_t cap, size_t *reply_len);

#endif
