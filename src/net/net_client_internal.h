/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_NET_CLIENT_INTERNAL_H
#define RR_NET_CLIENT_INTERNAL_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "net_conn_internal.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/pool.h"
#include "ratchet/net/client.h"
#include "ratchet/platform/evloop.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/platform/thread.h"

struct rr_net_client_slot;
struct rr_net_client_loop;

/*
 * A request slot of one connection: the public part, then the server space. Each connection has a
 * first slot of its own; a request sent while others are in flight takes one from the pool of its
 * loop. Loop thread, but for done.
 */
typedef struct rr_net_conn_req {
	rr_net_client_req_t pub; /* first: rr_net_client_complete finds the slot from it */
	struct rr_net_client_slot *slot;
	struct rr_net_conn_req *next; /* the next request in flight of the connection */
	uint8_t *body;                /* the frame body of the request, freed once it is answered */
	bool done;                    /* under the mutex of the loop: the reply is filled */
	bool fenced;                  /* taken alone: nothing is read or pulled while it is in flight */
	bool pooled;                  /* from the pool of the loop, not the first slot */
	bool in_use;                  /* taken for a request and not yet given back */
	uint64_t reserved;            /* bytes held from large_memory until the slot is given back */
} rr_net_conn_req_t;

/* The bytes of a slot with req_bytes of server space after it. */
size_t rr_net_conn_req_bytes(size_t req_bytes);

/* The first slot of a connection. NULL on no memory. Loop thread. */
rr_net_conn_req_t *rr_net_conn_req_create(size_t req_bytes, struct rr_net_client_slot *slot);

/* A slot from the pool of the loop. NULL when the pool or the memory is full. Loop thread. */
rr_net_conn_req_t *rr_net_conn_req_get(struct rr_net_client_slot *slot);

/* Give back a slot whose request was answered: to the pool, or keep the first one. Loop thread. */
void rr_net_conn_req_put(rr_net_conn_req_t *r);

/* Free the first slot of a connection. Takes NULL. */
void rr_net_conn_req_destroy(rr_net_conn_req_t *r);

/* What one entry of the send queue holds. Each area is queued at most once at a time. */
#define RR_NET_SEND_PING 0u /* the ping area */
#define RR_NET_SEND_PONG 1u /* the pong area */
#define RR_NET_SEND_OWN 2u  /* the own area: a hello or an error of the connection itself */
#define RR_NET_SEND_HDR 3u  /* the header of the reply */
#define RR_NET_SEND_BODY 4u /* the body of the reply, from the request slot or its big body */
#define RR_NET_SEND_FEED 5u /* a frame lent by a feed: not asked again until sent */

/* The four areas, the reply in two parts, and one frame from each feed. */
#define RR_NET_SEND_ENTRIES (5u + RR_NET_CLIENT_FEEDS_MAX)

/* Room for the frames that the connection sends of its own: SERVER_HELLO or ERROR. */
#define RR_NET_SEND_OWN_BYTES                                                                      \
	(RR_NET_FRAME_HEADER_BYTES + (RR_NET_SERVER_HELLO_BYTES > RR_NET_ERROR_BYTES                   \
	                                  ? RR_NET_SERVER_HELLO_BYTES                                  \
									  : RR_NET_ERROR_BYTES))

typedef struct rr_net_send_entry {
	const uint8_t *data;
	size_t len;
	uint8_t what; /* RR_NET_SEND_* */
	uint8_t feed; /* RR_NET_SEND_FEED: the index of the feed */
} rr_net_send_entry_t;

/*
 * The frames that wait to go out, in order. Only the frames of the connection itself are copied:
 * a reply and a feed frame are sent from where they are, so a reply must stay put until it is
 * sent. Loop thread.
 */
typedef struct rr_net_send_queue {
	rr_net_send_entry_t entries[RR_NET_SEND_ENTRIES];
	size_t head;
	size_t count;
	size_t sent;   /* bytes of the head entry already sent */
	size_t bytes;  /* bytes queued and not yet sent */
	uint8_t *big;  /* the big body of the reply while it is queued: freed once sent */
	uint16_t busy; /* bit (1 << RR_NET_SEND_*) while that area is queued; feeds from bit 8 */
	uint8_t ping[RR_NET_FRAME_HEADER_BYTES + RR_NET_PING_BYTES];
	uint8_t pong[RR_NET_FRAME_HEADER_BYTES + RR_NET_PING_BYTES];
	uint8_t hdr[RR_NET_FRAME_HEADER_BYTES];
	uint8_t own[RR_NET_SEND_OWN_BYTES];
} rr_net_send_queue_t;

/* The busy bit of an area and of a feed in rr_net_send_queue_t.busy. */
#define RR_NET_SEND_BIT(what) ((uint16_t) (1u << (what)))
#define RR_NET_SEND_FEED_BIT(i) ((uint16_t) (1u << (8u + (i))))

_Static_assert(RR_NET_SEND_FEED < 8u && RR_NET_CLIENT_FEEDS_MAX <= 8u, "the bits fit in busy");

/* Queue a frame part from data, which must stay valid until it is sent. Its area becomes busy. */
void rr_net_send_push(rr_net_send_queue_t *q, uint8_t what, uint8_t feed, const uint8_t *data,
                      size_t len);

/*
 * Write what the socket takes. *moved is set when a byte went out. *want is the wait the next write
 * needs, or RR_NET_IO_DONE when the queue is empty. False when the write failed.
 */
bool rr_net_send_flush(rr_net_send_queue_t *q, rr_net_conn_t *c, bool *moved, rr_net_io_t *want);

/* Drop every entry and free the big body. Feed frames stay with their feeds. */
void rr_net_send_clear(rr_net_send_queue_t *q);

/*
 * One feed of a connection in the list of its key at its loop. Loop thread only; the count of
 * the key is kept under the mutex of the loop.
 */
typedef struct rr_net_feed_ref {
	struct rr_net_client_slot *slot;
	struct rr_net_feed_ref *next;
	struct rr_net_feed_ref *prev;
	uint32_t entry; /* the place of its key in the key table of the loop */
} rr_net_feed_ref_t;

/*
 * A feed key that some connection of the loop reads from. key, count and pending are under the
 * mutex of the loop: the waking thread reads them. head is the loop thread's only. An entry stays
 * when its count falls to 0, so its place never moves.
 */
typedef struct rr_net_feed_key {
	uint32_t key;
	uint32_t count; /* feeds of the loop with this key */
	bool pending;   /* woken and not yet taken by the loop */
	rr_net_feed_ref_t *head;
} rr_net_feed_key_t;

/* Where a connection is in its life. */
typedef enum rr_net_client_phase {
	RR_NET_PH_NEW = 0,  /* handed to the loop, not yet checked */
	RR_NET_PH_ADMIT,    /* an ADMIT before the hello waits */
	RR_NET_PH_SERVING,  /* the hello went out: requests are served */
	RR_NET_PH_DRAINING, /* a write failed: only whole ACKs already received are handled */
	RR_NET_PH_FLUSH,    /* a last frame goes out, then the connection closes */
	RR_NET_PH_CLOSING,  /* waits for its request, tells the server, then ends */
	RR_NET_PH_DONE      /* ended: the loop lets go of the slot */
} rr_net_client_phase_t;

/*
 * One client connection. The listener thread picks a free slot, fills it and hands it to a loop;
 * from then on only that loop touches it, but for ready_next, on_ready and completed (under the
 * mutex of the loop). The loop sets done when it lets go; then the listener may use it again.
 */
typedef struct rr_net_client_slot {
	struct rr_net_clients *owner;
	struct rr_net_client_loop *loop;
	bool in_use;       /* listener thread */
	_Atomic bool done; /* the loop has let go of the slot */
	int pool;          /* the RR_NET_POOL_* that the connection claimed, or -1 */
	rr_net_conn_t *conn;
	rr_net_client_hello_t hello;
	uint64_t session_id;
	uint64_t principal_hash; /* set only while an extension has hooks */
	uint64_t start_us;       /* when the connection was accepted */

	/* Under the mutex of the loop. */
	struct rr_net_client_slot *ready_next;
	bool on_ready;
	bool completed; /* a request in flight was completed */

	/* Loop thread. */
	bool attached;       /* in the list of the loop */
	bool got_completion; /* a completion was taken from the ready list and not yet handled */
	struct rr_net_client_slot *taken_next; /* the ready list as the loop took it */
	bool registered;                       /* the socket is in the event loop */
	bool peer_gone;                        /* the peer hung up while a request was in flight */
	bool slot_wait;                        /* no slot for the frame at the header: wait */
	bool at_limit;                         /* the limit in flight was reached and logged */
	bool budget_wait;     /* the frame at the header waits for large_memory: counted in waiters */
	bool budget_listed;   /* in the budget list of the loop, maybe no longer waiting */
	uint64_t budget_need; /* the bytes it waits for */
	uint64_t budget_prepaid; /* reserved for it by a budget wake, taken at the header */
	struct rr_net_client_slot *budget_next;
	bool established;           /* the hello went out */
	bool closed_asked;          /* the CLOSED request was made */
	bool off_checked;           /* restricted is set and this connection was checked since */
	bool restricted;            /* an ADMIT asked while restricted was set: admitted counts */
	bool again;                 /* stopped early to let others run: run it again soon */
	bool read_blocked_on_write; /* the last read wants the socket writable */
	bool write_blocked_on_read; /* the last write wants the socket readable */
	bool in_body;               /* the header is whole, its body is being read */
	uint8_t body_type;
	rr_net_client_phase_t phase;
	uint32_t watch;   /* the RR_EVLOOP_* interest given to the event loop */
	uint32_t events;  /* events reported and not yet handled */
	unsigned drained; /* RR_NET_PH_DRAINING: ACKs handled */
	uint8_t hdr[RR_NET_FRAME_HEADER_BYTES];
	size_t hdr_got;
	uint8_t *body; /* the body being read */
	uint32_t body_len;
	size_t body_got;
	uint64_t frame_deadline; /* a started header or body must finish by then */
	uint64_t idle_deadline;  /* a connection with no feed and no request by then is closed */
	uint64_t last_rx_us;     /* the last time that a byte came in */
	uint64_t last_ping_us;   /* the last PING that this node sent, 0 for none */
	uint64_t last_tx_us;     /* the last time a byte went out, or the queue was empty */
	uint64_t ping_token;
	void *feeds[RR_NET_CLIENT_FEEDS_MAX];
	rr_net_feed_ref_t feed_refs[RR_NET_CLIENT_FEEDS_MAX]; /* the same places as feeds */
	size_t feed_count;
	size_t feed_next;        /* where the next round of polling starts */
	bool feeds_due;          /* a feed may have a frame: a wake, an attach, an answer or a write */
	bool woken;              /* in the woken list of the loop */
	rr_net_conn_req_t *req;  /* the first slot */
	rr_net_conn_req_t *next; /* the slot for the frame being read, taken at its header */
	rr_net_conn_req_t *head; /* the requests in flight, in the order they were read */
	rr_net_conn_req_t *tail; /* the last one */
	rr_net_conn_req_t *sending; /* answered: its reply is in the send queue */
	uint32_t in_flight;         /* requests from head to tail */
	uint32_t limit;             /* the max in flight that the hello announced */
	uint32_t fenced;            /* fenced requests in flight: 0 or 1 */
	rr_net_send_queue_t out;
	char principal[RR_NET_PRINCIPAL_MAX];
} rr_net_client_slot_t;

/* One event loop thread and the connections it serves. */
typedef struct rr_net_client_loop {
	struct rr_net_clients *owner;
	rr_evloop_t ev;
	rr_thread_t thread;
	rr_mutex_t mu; /* the ready list */
	rr_net_client_slot_t *ready_head;
	rr_net_client_slot_t *ready_tail;
	rr_net_feed_key_t *keys; /* key_count entries of key_cap places; changed by the loop thread */
	size_t key_count;
	size_t key_cap;
	bool keys_pending; /* some entry is pending */
	bool budget_due;   /* large_memory was given back while some connection waited for it */
	uint32_t index;    /* the place of the loop, for the log */
	bool ev_ready;
	bool mu_ready;
	bool started;
	rr_pool_t *reqs; /* the slots beyond the first of each connection */
	/* Loop thread. */
	uint32_t *taken;              /* key_cap places: the pending keys as the loop took them */
	rr_net_client_slot_t **conns; /* owner->cap places */
	rr_net_client_slot_t **woken; /* owner->cap places: the connections a key wake runs */
	size_t conn_count;
	uint64_t next_sweep_us;
	rr_net_client_slot_t *budget_head; /* the connections that wait for large_memory, in order */
	rr_net_client_slot_t *budget_tail;
	bool any_again;         /* a connection stopped early: run every connection again at once */
	bool any_done;          /* a connection ended: let go of it */
	char pad[RR_CACHELINE]; /* keeps the ready list of the next loop off this line */
} rr_net_client_loop_t;

/* The pools of connection counts: max_connections, then the two reserves. */
#define RR_NET_POOL_NORMAL 0
#define RR_NET_POOL_MONITOR 1
#define RR_NET_POOL_ADMIN 2
#define RR_NET_POOLS 3

typedef struct rr_net_clients {
	rr_net_client_hooks_t hooks;
	rr_net_client_slot_t *slots; /* cap slots */
	size_t cap;
	rr_net_client_loop_t *loops;
	size_t loop_count;
	uint64_t send_buffer_bytes;
	uint64_t send_stall_us;
	/* The live settings. The listener thread, the loops and the Raft thread share them. */
	_Atomic uint32_t keepalive_ms;
	_Atomic uint32_t limits[RR_NET_POOLS]; /* connections allowed per pool, at most caps */
	_Atomic uint32_t used[RR_NET_POOLS];   /* connections that hold a place in each pool */
	uint32_t caps[RR_NET_POOLS];           /* the start values of limits */
	_Atomic uint32_t txn_max_bytes;
	_Atomic uint32_t txn_max_messages;
	_Atomic uint32_t txn_timeout_ms;
	_Atomic uint32_t max_in_flight; /* announced in the hello: a connection keeps its own */
	_Atomic bool restricted;
	/* large_memory left, and the connections that wait for it. Both seq_cst: see client_budget.c */
	_Atomic uint64_t large_free;
	_Atomic uint32_t large_waiters;
	_Atomic bool refusing;        /* the server drains before it stops: a new hello gets STOPPING */
	const _Atomic bool *stopping; /* the owner of the listener is stopping */
	_Atomic bool halt;            /* destroy without a stop of the owner: the loops end too */
	uint64_t next_session;        /* listener thread */
	uint64_t refused;             /* listener thread: connections refused since the last warning */
	uint64_t last_warn_us;        /* listener thread */
} rr_net_clients_t;

/* NULL on bad hooks or no memory. stopping outlives the result. Starts the loop threads. */
rr_net_clients_t *rr_net_clients_create(const rr_net_client_hooks_t *hooks,
                                        const _Atomic bool *stopping);

/* Use new settings for connections adopted and frames served from now on. Any thread. */
void rr_net_clients_set_limits(rr_net_clients_t *cl, const rr_net_client_limits_t *lim);

/*
 * Hand an accepted client to a loop, and take over a.conn. With no free slot the client gets a
 * TOO_MANY_CONNECTIONS error frame and the connection is closed. Listener thread only.
 */
void rr_net_clients_adopt(rr_net_clients_t *cl, rr_net_accepted_t *a);

/* Take a normal place. False when none is free. */
bool rr_net_clients_claim_normal(rr_net_clients_t *cl, rr_net_client_slot_t *s);

/* Take a reserved place for the class: admin takes an admin place, then a monitor place. */
bool rr_net_clients_claim_class(rr_net_clients_t *cl, rr_net_client_slot_t *s, int cls);

/* True when some reserved place is allowed, so the class of a client can matter. */
bool rr_net_clients_has_reserve(const rr_net_clients_t *cl);

/* Give the place of the slot back. Does nothing when the slot holds none. */
void rr_net_clients_release(rr_net_clients_t *cl, rr_net_client_slot_t *s);

/* Once the stopping flag is set: let each loop end its connections, then free everything. */
void rr_net_clients_destroy(rr_net_clients_t *cl);

/* Tell the loops that hold a feed with this key that it may have frames. Any thread. */
void rr_net_clients_wake_key(rr_net_clients_t *cl, uint32_t key);

/* The budget of large requests (client_budget.c). */

/* Take bytes from large_memory. False when they are not there. Any thread. */
bool rr_net_budget_take(rr_net_clients_t *cl, uint64_t bytes);

/* Give bytes back, and wake the loops when some connection waits. Any thread. */
void rr_net_budget_give(rr_net_clients_t *cl, uint64_t bytes);

/*
 * Reserve what a request beyond the first takes before its body is read. False: it waits, and
 * the connection joins the budget list of its loop. Loop thread.
 */
bool rr_net_budget_reserve(rr_net_client_slot_t *s, rr_net_conn_req_t *r, uint32_t body_len);

/* Stop waiting: a request of its own gave its slot back, so the frame tries again. Loop thread. */
void rr_net_budget_unwait(rr_net_client_slot_t *s);

/* The connection ends: leave the list and give back what a wake reserved for it. Loop thread. */
void rr_net_budget_leave(rr_net_client_slot_t *s);

/* Hand large_memory to the waiting connections in order, and run them. Loop thread. */
void rr_net_budget_run(rr_net_client_loop_t *lp, uint64_t now);

/* Loops (client_loop.c). */
rr_status_t rr_net_client_loops_start(rr_net_clients_t *cl);

/* Wake the loops and join them. They end once the stopping flag is set and their connections ended.
 */
void rr_net_client_loops_stop(rr_net_clients_t *cl);

/* Give a new connection to its loop. Any thread. */
void rr_net_client_loop_post(rr_net_client_slot_t *s);

/* The reply of a request in flight is filled: tell its loop. Any thread. */
void rr_net_client_loop_complete(rr_net_conn_req_t *r);

/* Whether the request in flight was completed. Loop thread. */
bool rr_net_client_loop_done(const rr_net_conn_req_t *r);

/* Put feed place i of the slot in the list of key. False on no memory. Loop thread. */
bool rr_net_client_loop_link(rr_net_client_slot_t *s, size_t i, uint32_t key);

/* Take every feed of the slot out of the lists of its loop. Loop thread. */
void rr_net_client_loop_unlink(rr_net_client_slot_t *s);

/* Take feed place i of the slot out of the list of its key. Loop thread. */
void rr_net_client_loop_unlink_feed(rr_net_client_slot_t *s, size_t i);

/* Connection steps (client_serve.c). Loop thread. */

/* Run the connection: what its events, its completion and its timers allow. */
void rr_net_client_run(rr_net_client_slot_t *s, uint64_t now);

/* Look at the timers of the connection, then run it. */
void rr_net_client_sweep(rr_net_client_slot_t *s, uint64_t now);

/* The loop stops: end the connection without sending what waits. */
void rr_net_client_stop(rr_net_client_slot_t *s, uint64_t now);

#endif
