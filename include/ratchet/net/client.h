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
 * that opens a feed sets feed and feed_key: the connection sends the reply, then asks the feed for
 * frames whenever rr_net_peers_wake_clients names its key, until the connection ends, and then
 * releases it. The reference it holds belongs to the connection. A connection whose places are
 * all taken releases a feed that is over for the new one; with none over it releases the new feed,
 * sends ERROR LIMIT in place of the reply and closes.
 */
typedef struct rr_net_client_reply {
	uint8_t type;
	bool end; /* the outcome is not known here: the connection closes and sends nothing */
	uint8_t body[RR_NET_CLIENT_REPLY_MAX];
	size_t len;
	void *feed;
	uint32_t feed_key; /* the server's: the group of the feed. Wakes name it */
	/*
	 * Optional. A body that does not fit the array: from rr_alloc, len bytes. The connection sends
	 * it instead of body and frees it after the send. Zero when unused.
	 */
	uint8_t *big;
} rr_net_client_reply_t;

/* What a request asks. A frame comes from the client; the other kinds come from the connection. */
#define RR_NET_CLIENT_REQ_FRAME 0u  /* type, body and len hold a request frame */
#define RR_NET_CLIENT_REQ_ADMIT 1u  /* may the principal connect: set admitted and cls, no reply */
#define RR_NET_CLIENT_REQ_CLOSED 2u /* the session ended after its last request: no reply */

/*
 * One request of a connection. The connection owns it: one per connection, kept from the hello to
 * the close. The body and the server space stay valid until the request is complete.
 */
typedef struct rr_net_client_req {
	uint8_t kind; /* RR_NET_CLIENT_REQ_* */
	uint8_t type;
	bool admitted;       /* RR_NET_CLIENT_REQ_ADMIT: the principal may connect while restricted */
	int cls;             /* RR_NET_CLIENT_REQ_ADMIT: the RR_NET_CLASS_* of the principal */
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

/* The class of a client connection, from an ADMIT request. */
#define RR_NET_CLASS_NORMAL 0
#define RR_NET_CLASS_MONITOR 1
#define RR_NET_CLASS_ADMIN 2

/* The kinds of request beyond frames that the server answers, for hooks.asks. */
#define RR_NET_CLIENT_ASK_ADMIT 1u
#define RR_NET_CLIENT_ASK_CLOSED 2u

/*
 * What the server gives the network layer to serve clients on the listener. Event loop threads
 * serve the client connections, each connection on one of them. The principal is the SPIFFE ID of
 * the client certificate: the client never sends it.
 */
typedef struct rr_net_client_hooks {
	/*
	 * Called on a loop thread for each request, frames in the order the client sent them, with a
	 * zero reply. Returns RR_NET_CLIENT_DONE with the reply filled, or RR_NET_CLIENT_PENDING: the
	 * next request waits until rr_net_client_complete. It must not block: other connections share
	 * the thread.
	 */
	int (*handle)(void *ctx, uint64_t session_id, const char *principal, rr_net_client_req_t *req);
	/*
	 * Optional, both or neither. A feed pushes frames that the client did not ask for, such as
	 * messages. feed_next runs on the loop thread, never blocks, and gives a whole frame (header
	 * and body) that stays valid until the next call for the same feed, or false when it has none
	 * now. The connection calls it again soon, and after every frame that the client sends.
	 * feed_release runs once per feed on the loop thread, when the connection ends or when a new
	 * feed takes the place of one that is over.
	 */
	bool (*feed_next)(void *ctx, void *feed, const uint8_t **frame, size_t *len);
	void (*feed_release)(void *ctx, void *feed);
	/*
	 * Optional. True for a request frame type that may be in flight with others of its connection.
	 * Any other request is taken alone: it is read only when nothing is in flight, nothing is read
	 * after it and no feed frame is sent until its reply is queued. NULL: every request alone.
	 */
	bool (*pipelines)(uint8_t type);
	/*
	 * RR_NET_CLIENT_ASK_* bits. ADMIT: handle gets an ADMIT request before the hello while
	 * restricted is set, again when restricted turns true, and before the hello when
	 * max_connections is full. Without it no client is allowed while restricted is set and every
	 * client is normal. CLOSED: handle gets a CLOSED request once, after the last request.
	 */
	uint32_t asks;
	bool restricted;            /* true: only a principal that ADMIT allows may connect or stay */
	uint32_t keepalive_ms;      /* 0 turns pings off. See PING in protocol.h */
	uint32_t max_connections;   /* at least 1. More connections get TOO_MANY_CONNECTIONS */
	uint32_t reserved_monitor;  /* extra connections for monitor and admin clients */
	uint32_t reserved_admin;    /* extra connections for admin clients, after the monitor ones */
	uint32_t max_message_bytes; /* announced in SERVER_HELLO, as are the next three */
	uint32_t txn_max_bytes;
	uint32_t txn_max_messages;
	uint32_t txn_timeout_ms;
	uint32_t max_in_flight; /* requests a connection may send before it reads a reply, 0 for 1 */
	/*
	 * A request beyond the first in flight of its connection whose body is over large_threshold
	 * reserves its slot and body from large_memory before its body is read, and waits in the socket
	 * until it can. 0 for large_memory: no bound.
	 */
	uint32_t large_threshold;
	uint64_t large_memory;
	size_t req_bytes; /* the server space of the request of each connection, 0 for none */
	/*
	 * Bytes waiting to be sent past which a connection stops reading requests and pulling feeds;
	 * one whole frame always fits on top. 0 for RR_NET_CLIENT_SEND_BUFFER_DEFAULT.
	 */
	uint64_t send_buffer_bytes;
	uint32_t send_stall_ms; /* close when nothing was sent for this long. 0 for the default */
	uint32_t threads;       /* event loops for client connections, 0 for 1 */
	void *ctx;
	/*
	 * Optional. Loop thread, never blocks. True when the feed gives no frame ever again: a
	 * connection with every place taken gives the place of such a feed to a new one once the last
	 * frame of the old one is sent. NULL: a feed is never over.
	 */
	bool (*feed_over)(void *ctx, void *feed);
} rr_net_client_hooks_t;

/* The bytes of one request slot with req_bytes of server space: what an extra request holds. */
size_t rr_net_client_slot_bytes(size_t req_bytes);

/* The defaults of send_buffer_bytes and send_stall_ms. */
#define RR_NET_CLIENT_SEND_BUFFER_DEFAULT (1024u * 1024u)
#define RR_NET_CLIENT_SEND_STALL_MS_DEFAULT 10000u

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
	uint32_t max_in_flight;
} rr_net_client_limits_t;

#endif
