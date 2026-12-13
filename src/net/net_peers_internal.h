/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_NET_PEERS_INTERNAL_H
#define RR_NET_PEERS_INTERNAL_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "net_client_internal.h"
#include "net_conn_internal.h"
#include "ratchet/net/msg.h"
#include "ratchet/net/node_address.h"
#include "ratchet/net/peers.h"
#include "ratchet/platform/cond.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/platform/socket.h"
#include "ratchet/platform/thread.h"
#include "ratchet/platform/wakeup.h"

#define RR_NET_QUEUE_BYTES_DEFAULT (64ull * 1024 * 1024)
#define RR_NET_FRAME_BYTES_DEFAULT (256u * 1024u)
#define RR_NET_CONNECT_MS 2000u
#define RR_NET_HANDSHAKE_MS_DEFAULT 1000u
#define RR_NET_RETRY_MS 500u
#define RR_NET_REDIAL_MAX_MS 30000u /* a guess: the longest pause before a redial */
#define RR_NET_IDLE_MS 30000u
#define RR_NET_POLL_MS 100u
#define RR_NET_LINKS_MAX 16u /* slots for the links to other nodes */

/*
 * One message waiting to be sent. A whole frame (frag false): data holds the header and the body.
 * A large message (frag true): data holds the body only, and the writer cuts it into FRAGMENT
 * frames.
 */
typedef struct rr_net_out {
	struct rr_net_out *next;
	size_t len;
	uint32_t group_id; /* used by the fragment headers */
	bool frag;
	uint8_t data[];
} rr_net_out_t;

/*
 * One received message. entries and the payloads point into body. type is the frame type that
 * carried it: RR_NET_FRAME_CONSENSUS has a decoded message, an auxiliary type has only the body.
 */
typedef struct rr_net_in {
	struct rr_net_in *next;
	uint8_t type;
	uint32_t group_id;
	int32_t from;
	uint8_t *body;
	size_t body_len;
	rr_net_decoded_t decoded;
} rr_net_in_t;

typedef struct rr_net_link {
	struct rr_net_peers *owner;
	bool in_use;            /* the slot holds a link, possibly one that is going away */
	bool active;            /* visible to lookups: false once the node is removed */
	_Atomic bool removed;   /* the node was removed: the thread ends */
	_Atomic bool done;      /* the thread has ended and can be joined */
	uint64_t frag_reported; /* frag_seen as of the last rr_net_peers_take_progress */
	int32_t id;
	char host[RR_NODE_HOST_MAX + 1];
	uint16_t port;
	bool dial; /* this node connects to the peer */
	rr_thread_t thread;
	bool thread_started;
	rr_wakeup_t wake;
	bool wake_ready;

	rr_mutex_t mu;
	rr_cond_t cv; /* a connection arrived, or the node stops */
	bool sync_ready;
	rr_net_conn_t *pending; /* an accepted link that waits for the thread */
	bool up;                /* a link is live: send queues */
	rr_net_out_t *out_head;
	rr_net_out_t *out_tail;
	uint64_t out_bytes;

	_Atomic bool peer_fresh;       /* the live link: the peer said it has applied nothing */
	_Atomic bool fresh_unreported; /* peer_fresh is new since rr_net_peers_take_fresh */
	_Atomic bool kill;             /* close the live link */
	_Atomic uint64_t frag_seen;    /* FRAGMENT frames received on this link */
} rr_net_link_t;

/* The current TLS objects, with a reference that the caller gives back with _release. */
rr_net_tls_ref_t *rr_net_peers_tls_acquire(rr_net_peers_t *p);
void rr_net_tls_ref_release(rr_net_tls_ref_t *r);

/* Build the first TLS object. */
rr_status_t rr_net_peers_tls_init(rr_net_peers_t *p, const rr_net_peers_config_t *cfg);
void rr_net_peers_tls_free(rr_net_peers_t *p);

struct rr_net_peers {
	int32_t node_id;
	uint64_t queue_bytes;
	uint32_t frame_bytes;          /* the largest chunk of a fragment this node sends */
	_Atomic uint32_t handshake_ms; /* time for one handshake in all, read when it starts */
	rr_net_tls_ref_t *tls;         /* replaced by rr_net_peers_reload_tls. Take it with _acquire. */
	rr_mutex_t tls_mu;
	bool tls_mu_ready;
	_Atomic uint64_t tls_loads; /* TLS contexts built: 1 at start, one more for each reload */
	char self_host[RR_NODE_HOST_MAX + 1]; /* node address of the first certificate */
	uint16_t self_port;                   /* 0 when that certificate has none */

	rr_net_link_t *links; /* RR_NET_LINKS_MAX slots */
	size_t link_count;    /* slots in use or used before */
	rr_mutex_t links_mu;  /* the accept thread reads the table, the Raft thread changes it */
	bool links_mu_ready;

	rr_socket_t listener;
	rr_thread_t accept_thread;
	bool accept_started;
	rr_net_clients_t *clients; /* NULL when the listener carries node links only */

	_Atomic bool stopping;
	_Atomic bool fresh; /* this node says in its HELLO that it has applied nothing */

	rr_mutex_t in_mu;
	bool in_mu_ready;
	rr_net_in_t *in_head;
	rr_net_in_t *in_tail;
	uint64_t in_bytes;
	_Atomic uint64_t in_count;

	void (*wake)(void *ctx);
	void *wake_ctx;

	rr_net_aux_fn aux_fn; /* set before the first drain: the Raft thread reads it */
	void *aux_ctx;
};

/* Set up and tear down the resources of a link slot. */
rr_status_t rr_net_link_init(rr_net_peers_t *p, rr_net_link_t *l, const rr_net_peer_t *peer);
void rr_net_link_destroy(rr_net_link_t *l);

/* An active link. The Raft thread calls it freely: the accept thread holds links_mu. */
rr_net_link_t *rr_net_find_link(rr_net_peers_t *p, int32_t id);

/* The thread of a link: dial or wait, then serve until the link fails. */
void *rr_net_link_main(void *arg);

/* Serve one live link until it ends. Owns conn. Returns true when the link received data. */
bool rr_net_link_serve(rr_net_link_t *l, rr_net_conn_t *conn);

/* The thread that accepts links from peers with a lower id. */
void *rr_net_accept_main(void *arg);

/* Move a completed message to the queue of received messages. False when the queue is full. */
bool rr_net_inbound_push(rr_net_peers_t *p, rr_net_in_t *item);

void rr_net_out_free_all(rr_net_link_t *l);
void rr_net_in_free(rr_net_in_t *item);

#endif
