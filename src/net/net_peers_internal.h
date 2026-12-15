/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_NET_PEERS_INTERNAL_H
#define RR_NET_PEERS_INTERNAL_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "net_client_internal.h"
#include "net_conn_internal.h"
#include "ratchet/core/limits.h"
#include "ratchet/core/macros.h"
#include "ratchet/net/frame.h"
#include "ratchet/net/msg.h"
#include "ratchet/net/node_address.h"
#include "ratchet/net/peers.h"
#include "ratchet/platform/cond.h"
#include "ratchet/platform/evloop.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/platform/socket.h"
#include "ratchet/platform/thread.h"

#define RR_NET_QUEUE_BYTES_DEFAULT (64ull * 1024 * 1024)
#define RR_NET_FRAME_BYTES_DEFAULT (256u * 1024u)
#define RR_NET_CONNECT_MS 2000u
#define RR_NET_HANDSHAKE_MS_DEFAULT 1000u
#define RR_NET_RETRY_MS 500u
#define RR_NET_REDIAL_MAX_MS 30000u /* a guess: the longest pause before a redial */
#define RR_NET_IDLE_MS 30000u
#define RR_NET_POLL_MS 100u /* a loop rests this long after a failed wait or accept */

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

/* Where a link is. The loop thread of the link moves it on. */
typedef enum rr_net_link_state {
	RR_NET_LINK_IDLE = 0,   /* accept side: waits for the peer to connect */
	RR_NET_LINK_PAUSE,      /* dial side: waits for deadline_us before the next dial */
	RR_NET_LINK_RESOLVING,  /* the resolver thread holds the link */
	RR_NET_LINK_CONNECTING, /* a TCP connect to addrs.addr[addr_next] is in progress */
	RR_NET_LINK_HANDSHAKE,  /* TLS and HELLO, as steps */
	RR_NET_LINK_LIVE        /* frames move */
} rr_net_link_state_t;

/* The read and write state of a live link. Owned by the loop thread of the link. */
typedef struct rr_net_live {
	rr_net_conn_t *c;

	uint8_t hdr[RR_NET_FRAME_HEADER_BYTES];
	size_t hdr_have;
	bool have_hdr;
	rr_net_frame_header_t fh;
	rr_net_in_t *in; /* the message being read */
	size_t body_have;
	rr_net_in_t *ready; /* a whole message that waits for room in the received queue */

	rr_net_out_t *cur; /* the message being written */
	size_t cur_off;    /* bytes of the current frame already written */
	size_t frag_pos;   /* body bytes of cur before the current fragment */
	size_t chunk;      /* body bytes in the current frame */
	size_t pre_len;    /* bytes of pre to write before the chunk */
	uint8_t pre[RR_NET_FRAME_HEADER_BYTES + RR_NET_FRAG_PREFIX_MAX];

	uint8_t *assembled; /* the message that fragments are building */
	uint32_t asm_group;
	size_t asm_total;
	size_t asm_have;

	uint64_t last_rx_us;
	uint64_t now_us; /* the time of the current pass */
	bool want_r;
	bool want_w;
	bool more;  /* a budget ran out: pump again without waiting */
	bool heard; /* the link received data */
} rr_net_live_t;

struct rr_net_loop;

typedef struct rr_net_link {
	struct rr_net_peers *owner;
	struct rr_net_loop *loop; /* the loop thread that serves the link, set at init */
	bool in_use;              /* the slot holds a link, possibly one that is going away */
	bool active;              /* visible to lookups: false once the node is removed */
	_Atomic bool removed;     /* the node was removed: the loop lets the link go */
	_Atomic bool done;        /* the loop let the link go: the slot can be freed */
	uint64_t frag_reported;   /* frag_seen as of the last rr_net_peers_take_progress */
	int32_t id;
	char host[RR_NODE_HOST_MAX + 1];
	uint16_t port;
	bool dial; /* this node connects to the peer */

	rr_mutex_t mu;
	bool mu_ready;
	rr_net_conn_t *pending; /* an accepted link that waits for the loop */
	bool up;                /* a link is live: send queues */
	rr_net_out_t *out_head;
	rr_net_out_t *out_tail;
	uint64_t out_bytes;

	_Atomic bool peer_fresh;       /* the live link: the peer said it has applied nothing */
	_Atomic bool fresh_unreported; /* peer_fresh is new since rr_net_peers_take_fresh */
	_Atomic bool kill;             /* close the live link */
	_Atomic uint64_t frag_seen;    /* FRAGMENT frames received on this link */

	/* Under the mutex of the loop. */
	struct rr_net_link *ready_next;
	bool on_ready;
	bool resolve_posted; /* the resolver gave the link back */
	rr_status_t resolve_st;

	/* Under the mutex of the resolver. */
	struct rr_net_link *resolve_next;

	/* Owned by the loop thread; addrs by the resolver while the state is RESOLVING. */
	rr_net_link_state_t state;
	bool attached;   /* the loop serves the link */
	bool resolved;   /* a resolve result waits for the loop */
	bool registered; /* sock_fd is in the loop */
	bool again;      /* run the link in the next pass without waiting */
	bool poked;      /* the link was on the ready list */
	uint32_t events; /* reported by the last wait */
	uint32_t interest;
	uint32_t hs_limit_ms; /* the handshake limit of the current dial */
	uint32_t pause_ms;    /* the next pause after a link that heard nothing */
	uint64_t deadline_us;
	size_t addr_next;
	rr_socket_t dial_sock; /* CONNECTING */
	rr_net_tls_ref_t *hs_tls;
	rr_net_hs_t hs;
	rr_net_live_t live;
	rr_socket_addrs_t addrs;
} rr_net_link_t;

/* One loop thread and the links pinned to it. */
typedef struct rr_net_loop {
	struct rr_net_peers *owner;
	rr_evloop_t ev;
	bool ev_ready;
	rr_thread_t thread;
	bool started;
	rr_mutex_t mu; /* guards the ready list */
	bool mu_ready;
	rr_net_link_t *ready_head;
	rr_net_link_t *ready_tail;
	rr_net_link_t *links[RR_NET_LINKS_MAX]; /* attached links, loop thread only */
	size_t link_count;
	char pad[RR_CACHELINE]; /* keeps the ready list of the next loop off this line */
} rr_net_loop_t;

/* The current TLS objects, with a reference that the caller gives back with _release. */
rr_net_tls_ref_t *rr_net_peers_tls_acquire(rr_net_peers_t *p);
void rr_net_tls_ref_release(rr_net_tls_ref_t *r);

/* Build the first TLS object. */
rr_status_t rr_net_peers_tls_init(rr_net_peers_t *p, const rr_net_peers_config_t *cfg);
void rr_net_peers_tls_free(rr_net_peers_t *p);

/* A handshake of an accepted connection. Owned by the listener thread. */
typedef struct rr_net_accept_slot {
	rr_net_hs_t hs;
	rr_net_accepted_t accepted;
	rr_net_tls_ref_t *tls;
	uint64_t deadline_us;
	uint64_t fresh_until_us; /* until then it counts as fresh: it may still want CPU */
	uint32_t limit_ms;       /* handshake_ms when the handshake started */
	uint32_t events;         /* reported by the loop, not yet handled */
	bool registered;         /* the socket is in the loop of the listener */
} rr_net_accept_slot_t;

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
	rr_mutex_t links_mu;  /* the listener thread reads the table, the Raft thread changes it */
	bool links_mu_ready;

	rr_socket_t listener;
	rr_thread_t accept_thread;
	rr_evloop_t accept_ev; /* the listener and the handshakes in flight */
	/* Owned by the listener thread. */
	rr_net_accept_slot_t **accepting; /* handshakes in flight, accept_cap places */
	size_t accept_count;
	size_t accept_fresh;     /* handshakes in flight that started less than FRESH_MS ago */
	size_t accept_cap;       /* client connection limits at start plus RR_NET_LINKS_MAX */
	uint64_t accept_rest_us; /* no accept before this time, after an error */
	uint64_t full_warn_us;   /* the last warning that all handshake places were in use */
	bool listening;          /* the listener is in accept_ev */
	bool accept_started;
	bool accept_ev_ready;
	rr_net_clients_t *clients; /* NULL when the listener carries node links only */

	_Atomic bool stopping;
	_Atomic bool fresh; /* this node says in its HELLO that it has applied nothing */

	rr_mutex_t in_mu;
	bool in_mu_ready;
	rr_net_in_t *in_head;
	rr_net_in_t *in_tail;
	uint64_t in_bytes;
	bool in_blocked; /* a link holds a message that did not fit: drain wakes the loops */
	_Atomic uint64_t in_count;

	rr_net_loop_t *loops;
	size_t loop_count;

	rr_mutex_t res_mu; /* the queue of links to resolve */
	rr_cond_t res_cv;
	bool res_ready;
	rr_net_link_t *res_head;
	rr_net_link_t *res_tail;
	rr_thread_t res_thread;
	bool res_started;
#ifdef RR_TEST_HOOKS
	_Atomic uint32_t test_idle_ms;
	_Atomic uint32_t test_park_at;                           /* RR_NET_TEST_PARK_* */
	_Atomic uint32_t test_parked[RR_NET_TEST_PARK_RAN + 1u]; /* loops waiting, by point */
#endif

	void (*wake)(void *ctx);
	void *wake_ctx;

	rr_net_aux_fn aux_fn; /* set before the first drain: the Raft thread reads it */
	void *aux_ctx;
};

/* Set up and tear down the resources of a link slot. */
rr_status_t rr_net_link_init(rr_net_peers_t *p, rr_net_link_t *l, const rr_net_peer_t *peer);
void rr_net_link_destroy(rr_net_link_t *l);

/* An active link. The Raft thread calls it freely: the listener thread holds links_mu. */
rr_net_link_t *rr_net_find_link(rr_net_peers_t *p, int32_t id);

/*
 * The listener thread: accepts connections and runs their handshakes on one loop, at most
 * accept_cap at once. A node goes to its link, a client to the client slots.
 */
void *rr_net_accept_main(void *arg);

/* Start, wake and stop the loop threads, and the resolver thread. */
rr_status_t rr_net_loop_init(rr_net_peers_t *p, rr_net_loop_t *lp);
rr_status_t rr_net_loop_start(rr_net_loop_t *lp);
void rr_net_loop_join(rr_net_loop_t *lp);
void rr_net_loop_destroy(rr_net_loop_t *lp);

/*
 * Put a link on the ready list of its loop: something changed (a message queued, a kill, a remove,
 * an accepted connection, a resolve result). Any thread. Never blocks for long.
 */
void rr_net_loop_post(rr_net_link_t *l);

/* The resolver gives a link back with the status of its lookup. */
void rr_net_loop_post_resolved(rr_net_link_t *l, rr_status_t st);

/* End the wait of every loop thread. Any thread. */
void rr_net_loop_wake_all(rr_net_peers_t *p);

/* The resolver thread: looks up the address of a dialed link and posts it back to its loop. */
void *rr_net_resolve_main(void *arg);

/* Give a link to the resolver. Loop thread. */
void rr_net_resolve_queue(rr_net_link_t *l);

/* End the wait of the resolver thread on a stop. */
void rr_net_resolve_stop(rr_net_peers_t *p);

/* A link joins its loop: the dial side dials at once, the accept side waits. Loop thread. */
void rr_net_link_attach(rr_net_link_t *l, uint64_t now);

/* Run one link: commands, its state and its deadline. Loop thread. */
void rr_net_link_run(rr_net_link_t *l, uint32_t events, uint64_t now);

/* Let the resources of a link go, on a stop or a remove. Loop thread. */
void rr_net_link_release(rr_net_link_t *l);

/* A live link starts. Owns c. */
void rr_net_live_start(rr_net_link_t *l, rr_net_conn_t *c, uint64_t now);

/*
 * Move what can move without blocking; events are the ones the loop reported (0 for none). False
 * when the link failed or was idle too long: then call rr_net_live_end. *interest is what to wait
 * for, *again asks for the next pass without waiting.
 */
bool rr_net_live_pump(rr_net_link_t *l, uint64_t now, uint32_t events, uint32_t *interest,
                      bool *again);

/* Free the state of a live link and close it. True when the link received data. */
bool rr_net_live_end(rr_net_link_t *l);

/* The idle limit of a live link in ms. */
uint32_t rr_net_live_idle_ms(const rr_net_peers_t *p);

/* Move a completed message to the queue of received messages. False when the queue is full. */
bool rr_net_inbound_push(rr_net_peers_t *p, rr_net_in_t *item);

void rr_net_out_free_all(rr_net_link_t *l);
void rr_net_in_free(rr_net_in_t *item);

#endif
