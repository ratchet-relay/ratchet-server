/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_NET_PEERS_H
#define RR_NET_PEERS_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/consensus/consensus.h"
#include "ratchet/core/status.h"
#include "ratchet/net/client.h"

/*
 * Links between the nodes of a cluster, shared by all its consensus groups, over mTLS (TLS 1.3,
 * certificates on both sides). A node dials every peer with a higher id and accepts a link from
 * every peer with a lower id, so each pair has one link. A link is one TCP connection. One loop
 * thread serves every link with non-blocking I/O, and one resolver thread looks up the peer
 * addresses, so the thread count does not grow with the peers. A peer is trusted only when its
 * certificate carries one URI SAN spiffe://<domain>/node/<host>:<port> (see net/node_address.h) and
 * that address is the host and port of the peer, as written (no normalisation): another certificate
 * of the same CA is refused. The domain is not checked.
 *
 * Owner: the Raft thread calls send and drain. The loop thread, owned by this module, moves the
 * bytes. A message to a peer that is down, or whose queue is full, is dropped: Raft sends it again.
 * The listener also serves clients when the config has client hooks. The first frame decides: a
 * HELLO is a node, which needs the node certificate name, and a CLIENT_HELLO is a client, which
 * needs only a certificate of the CA with a SPIFFE ID.
 */
typedef struct rr_net_peers rr_net_peers_t;

typedef struct rr_net_peer {
	int32_t id;
	const char *host;
	uint16_t port;
} rr_net_peer_t;

typedef struct rr_net_peers_config {
	int32_t node_id;
	const rr_net_peer_t *peers; /* the other nodes, ids above 0 and unique */
	size_t peer_count;
	const char *listen_addr;
	uint16_t listen_port; /* 0 picks a free port: see rr_net_peers_port */
	const char *cert_path;
	const char *key_path;
	const char *ca_path;      /* verifies client certificates */
	const char *peer_ca_path; /* verifies node certificates. NULL or empty means ca_path */
	bool fresh;               /* say in the HELLO that this node has applied nothing: a joiner */
	/*
	 * Bytes held in the queue of each peer, and in the queue of received messages. A message that
	 * is larger than this passes when its queue is empty. 0 means 64 MB.
	 */
	uint64_t queue_bytes;
	/* Largest chunk of one fragment. A larger message is cut. 0 means 256 KB, at most 8 MB. */
	uint32_t frame_bytes;
	/* Time for the TLS handshake and the hello of a link, in all. 0 means 1 s. */
	uint32_t handshake_timeout_ms;
	/* Loop threads that run the node connections, at most RR_NET_LINKS_MAX. 0 means 1. */
	uint32_t threads;
	/* Called from a network thread after a message was queued. Must not block. May be NULL. */
	void (*wake)(void *ctx);
	void *ctx;
	/* NULL means the listener carries node links only. Copied at start. */
	const rr_net_client_hooks_t *clients;
} rr_net_peers_config_t;

/* Open the listener, load the TLS files and start the threads. */
rr_status_t rr_net_peers_start(const rr_net_peers_config_t *cfg, rr_net_peers_t **out);

/* Stop and join every thread, close every link and free the queues. */
void rr_net_peers_stop(rr_net_peers_t *p);

/*
 * Load the TLS files again and use them for every connection made after this call. A connection
 * that is open keeps the context it was made with. All four files are read and checked first: on
 * an error nothing changes and the status says why (RR_ERR_CRYPTO for a file that does not load or
 * a key that does not match). peer_ca may be empty, as at start. The node address of the new
 * certificate must be the one of the certificate used at start (or both have none): the node id is
 * a hash of it. A change is refused with RR_ERR_INVALID.
 * Call it on the thread that owns the peers (the Raft thread).
 */
rr_status_t rr_net_peers_reload_tls(rr_net_peers_t *p, const char *cert, const char *key,
                                    const char *ca, const char *peer_ca);

/* How many TLS contexts were built: 1 at start, one more for each reload. For tests. */
uint64_t rr_net_peers_tls_loads(const rr_net_peers_t *p);

/*
 * Whether the HELLO of this node says that it has applied nothing. It takes effect for the links
 * made after the call. Any thread.
 */
void rr_net_peers_set_fresh(rr_net_peers_t *p, bool fresh);

/*
 * Fill ids with the peers whose live link announced a fresh node since the last call, at most max.
 * Returns the count. A link that comes up again is reported again. Only the Raft thread calls it.
 */
size_t rr_net_peers_take_fresh(rr_net_peers_t *p, int32_t *ids, size_t max);

/* Close the live link to a node. The link dials or waits again. Raft thread. */
void rr_net_peers_close_link(rr_net_peers_t *p, int32_t id);

/* The port the listener is bound to. */
uint16_t rr_net_peers_port(const rr_net_peers_t *p);

/*
 * Queue a message of a group for a peer. It never blocks. RR_ERR_INVALID for an unknown peer or a
 * message above the largest frame body. A message above frame_bytes is sent as fragments. The bytes
 * are copied.
 */
rr_status_t rr_net_peers_send(rr_net_peers_t *p, uint32_t group_id, int32_t to,
                              const rr_consensus_msg_t *msg);

/*
 * Counts the fragments received from a peer. When it changes, bytes of a large message are
 * arriving, which is a sign of life of the sender. Safe from any thread. 0 for an unknown peer.
 */
uint64_t rr_net_peers_progress(rr_net_peers_t *p, int32_t id);

/*
 * Add a link to a node at run time, or do nothing when the node is known. The Raft thread calls it.
 * The node needs a certificate with the node address host:port of the peer. RR_ERR_INVALID for a
 * bad id or address, RR_ERR_NOMEM when all 16 slots are taken.
 */
rr_status_t rr_net_peers_add(rr_net_peers_t *p, const rr_net_peer_t *peer);

/*
 * Close the link to a node and refuse its connections from now on. It does not wait for the loop
 * to let the link go: a lookup of a dead host may take seconds. The slot is reused after that. An
 * unknown node is not an error.
 */
rr_status_t rr_net_peers_remove(rr_net_peers_t *p, int32_t id);

/*
 * Fill ids with the peers whose fragment counter changed since the last call, at most max.
 * Returns the count. Only the Raft thread calls it.
 */
size_t rr_net_peers_take_progress(rr_net_peers_t *p, int32_t *ids, size_t max);

/* True when received messages wait for rr_net_peers_drain. Safe from any thread. */
int rr_net_peers_has_inbound(rr_net_peers_t *p);

/*
 * Call fn for up to max received messages, in the order they arrived on each link. The message is
 * valid only during the call. If fn returns RR_ERR_INVALID the link of that peer is closed and
 * the drain goes on. Any other error stops the drain and is returned.
 */
typedef rr_status_t (*rr_net_recv_fn)(void *ctx, uint32_t group_id, int32_t from,
                                      const rr_consensus_msg_t *msg);

rr_status_t rr_net_peers_drain(rr_net_peers_t *p, size_t max, rr_net_recv_fn fn, void *ctx);

/*
 * Auxiliary frames (see CURSOR_UPDATE, LEASE_REQUEST and LEASE_RELEASE in net/protocol.h). Queue
 * one for a peer. It
 * never blocks and the bytes are copied. RR_ERR_INVALID for an unknown peer, an unknown type or a
 * body above RR_NET_AUX_BODY_MAX. A peer that is down, or a full queue, drops the frame and returns
 * RR_OK: the sender sends the state again.
 */
rr_status_t rr_net_peers_send_aux(rr_net_peers_t *p, uint32_t group_id, int32_t to, uint8_t type,
                                  const uint8_t *body, size_t len);

/*
 * Where received auxiliary frames go. rr_net_peers_drain calls fn on the Raft thread, in arrival
 * order with the consensus messages. The body is valid only during the call. RR_ERR_INVALID closes
 * the link of that peer. Any other error stops the drain. Without a handler the frames are dropped.
 * Set it once, before the first drain.
 */
typedef rr_status_t (*rr_net_aux_fn)(void *ctx, uint32_t group_id, int32_t from, uint8_t type,
                                     const uint8_t *body, size_t len);

void rr_net_peers_set_aux(rr_net_peers_t *p, rr_net_aux_fn fn, void *ctx);

/*
 * Tell the client connections whose feeds have this feed_key that they may have frames now: only
 * the loops that hold such a feed are woken, once each, and only those connections look. Safe from
 * any thread, never blocks for long. Does nothing when p is NULL or has no client listener.
 */
void rr_net_peers_wake_clients(rr_net_peers_t *p, uint32_t key);

/* A new client connection gets STOPPING from now on: the server drains before it stops. Any thread.
 */
void rr_net_peers_refuse_clients(rr_net_peers_t *p);

/* Change the client settings that may change at run time. No effect without client hooks. Any
 * thread. */
void rr_net_peers_set_client_limits(rr_net_peers_t *p, const rr_net_client_limits_t *lim);

/* Change the handshake limit (0 means 1 s). It takes effect for the next handshake. Any thread. */
void rr_net_peers_set_handshake_timeout(rr_net_peers_t *p, uint32_t ms);

#ifdef RR_TEST_HOOKS
/* Close a live link that received nothing for ms (0 means the default, 30 s). Any thread. */
void rr_net_peers_test_set_idle_ms(rr_net_peers_t *p, uint32_t ms);

#define RR_NET_TEST_PARK_OFF 0u
#define RR_NET_TEST_PARK_TAKEN 1u /* after a loop took its ready list */
#define RR_NET_TEST_PARK_RAN 2u   /* after a loop ran its links */

/*
 * Hold every loop thread at a point of its pass (RR_NET_TEST_PARK_*) until the point changes.
 * Returns how many loops wait at that point now. Any thread.
 */
size_t rr_net_peers_test_park(rr_net_peers_t *p, uint32_t at);
#endif

#endif
