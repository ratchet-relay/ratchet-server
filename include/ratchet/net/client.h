/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_NET_CLIENT_H
#define RR_NET_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/net/client_frame.h"

/*
 * Longest principal read from a client certificate, with the terminating zero: the full SPIFFE
 * length, RR_SPIFFE_ID_MAX, plus one.
 */
#define RR_NET_PRINCIPAL_MAX (RR_SPIFFE_ID_MAX + 1u)

/* Most feeds (open subscriptions) that one connection can hold. */
#define RR_NET_CLIENT_FEEDS_MAX 8u

/*
 * The reply to one request: a whole frame type and body. Type 0 means no reply is sent. A request
 * that opens a feed sets feed: the connection sends the reply, then polls the feed for frames until
 * the connection ends, and then releases it. The reference it holds belongs to the connection.
 */
typedef struct rr_net_client_reply {
	uint8_t type;
	bool end; /* the outcome is not known here: the connection closes and sends nothing */
	uint8_t body[RR_NET_CLIENT_REPLY_MAX];
	size_t len;
	void *feed;
	/*
	 * Optional. A body that does not fit the array: from rr_alloc, len bytes. The connection sends
	 * it instead of body and frees it after the send. Zero when unused.
	 */
	uint8_t *big;
} rr_net_client_reply_t;

/*
 * One request of a connection. The connection owns it: one per connection, kept from the first
 * request to the close. The body and the server space stay valid until the request is complete.
 */
typedef struct rr_net_client_req {
	uint8_t type;
	const uint8_t *body; /* checked only for its frame CRC and length */
	size_t len;
	rr_net_client_reply_t reply;
	void *server; /* hooks.req_bytes bytes for the server, or NULL when it asks for none */
} rr_net_client_req_t;

/* What handle returns. */
#define RR_NET_CLIENT_DONE 0    /* the reply is filled */
#define RR_NET_CLIENT_PENDING 1 /* rr_net_client_complete fills it later, from any thread */

/*
 * The reply of a request that handle left pending is filled. Call it once per pending request. The
 * connection owns the request again after it: do not touch it after the call.
 */
void rr_net_client_complete(rr_net_client_req_t *req);

/* The class of a client connection, from the classify hook. */
#define RR_NET_CLASS_NORMAL 0
#define RR_NET_CLASS_MONITOR 1
#define RR_NET_CLASS_ADMIN 2

/*
 * What the server gives the network layer to serve clients on the listener. One thread serves each
 * client connection. The principal is the SPIFFE ID of the client certificate: the client never
 * sends it.
 */
typedef struct rr_net_client_hooks {
	/*
	 * Called on a client thread for each request frame after the handshake, in the order the client
	 * sent them, with a zero reply. Returns RR_NET_CLIENT_DONE with the reply filled, or
	 * RR_NET_CLIENT_PENDING: the next request waits until rr_net_client_complete. It may block.
	 */
	int (*handle)(void *ctx, uint64_t session_id, const char *principal, rr_net_client_req_t *req);
	/* Optional. Called on the client thread once, after the last request of the session. */
	void (*closed)(void *ctx, uint64_t session_id);
	/*
	 * Optional, both or neither. A feed pushes frames that the client did not ask for, such as
	 * messages. feed_next runs on the client thread, never blocks, and gives a whole frame (header
	 * and body) that stays valid until the next call for the same feed, or false when it has none
	 * now. The connection calls it again soon, and after every frame that the client sends.
	 * feed_release runs once per feed on the client thread when the connection ends.
	 */
	bool (*feed_next)(void *ctx, void *feed, const uint8_t **frame, size_t *len);
	void (*feed_release)(void *ctx, void *feed);
	/*
	 * Optional. Called on a client thread, once before the hello while restricted is set, and again
	 * when restricted turns true. True lets the principal stay. It may block. Without it no client
	 * is allowed while restricted is set.
	 */
	bool (*admit)(void *ctx, const char *principal);
	/*
	 * Optional. Called on a client thread, once before the hello and only when max_connections
	 * is full. Returns an RR_NET_CLASS_* value. It may block. Without it every client is normal.
	 */
	int (*classify)(void *ctx, const char *principal);
	bool restricted;            /* true: only a principal that admit allows may connect or stay */
	uint32_t keepalive_ms;      /* 0 turns pings off. See PING in protocol.h */
	uint32_t max_connections;   /* at least 1. More connections get TOO_MANY_CONNECTIONS */
	uint32_t reserved_monitor;  /* extra connections for monitor and admin clients */
	uint32_t reserved_admin;    /* extra connections for admin clients, after the monitor ones */
	uint32_t max_message_bytes; /* announced in SERVER_HELLO, as are the next three */
	uint32_t txn_max_bytes;
	uint32_t txn_max_messages;
	uint32_t txn_timeout_ms;
	size_t req_bytes; /* the server space of the request of each connection, 0 for none */
	void *ctx;
} rr_net_client_hooks_t;

/* The hook settings that change while the node runs. The connection counts never exceed the start
 * values.
 */
typedef struct rr_net_client_limits {
	uint32_t keepalive_ms;
	uint32_t max_connections;
	uint32_t txn_max_bytes;
	uint32_t txn_max_messages;
	uint32_t txn_timeout_ms;
	bool restricted;
	uint32_t reserved_monitor;
	uint32_t reserved_admin;
} rr_net_client_limits_t;

#endif
