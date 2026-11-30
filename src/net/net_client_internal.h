#ifndef RR_NET_CLIENT_INTERNAL_H
#define RR_NET_CLIENT_INTERNAL_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "net/client.h"
#include "net_conn_internal.h"
#include "platform/mutex.h"
#include "platform/thread.h"
#include "platform/wakeup.h"

/*
 * Client connections of one node. The accept thread adopts and reaps connections. A client thread
 * owns its connection from adopt until it sets done. Nothing else touches a slot, so there is no
 * lock.
 */
typedef struct rr_net_client_slot {
	struct rr_net_clients *owner;
	rr_thread_t thread;
	bool in_use;
	_Atomic bool done; /* the thread has ended and can be joined */
	rr_net_conn_t *conn;
	rr_net_client_hello_t hello;
	char principal[RR_NET_PRINCIPAL_MAX];
	uint64_t session_id;
	uint64_t principal_hash; /* set only while an extension has hooks */
	uint64_t start_us;       /* when the connection was accepted */
} rr_net_client_slot_t;

typedef struct rr_net_clients {
	rr_net_client_hooks_t hooks;
	rr_net_client_slot_t *slots; /* hooks.max_connections slots */
	size_t cap;
	/* The live settings. The accept thread, client threads and the Raft thread share them. */
	_Atomic uint32_t keepalive_ms;
	_Atomic uint32_t limit; /* connections allowed, at most cap */
	_Atomic uint32_t txn_max_bytes;
	_Atomic uint32_t txn_max_messages;
	_Atomic uint32_t txn_timeout_ms;
	_Atomic bool restricted;
	const _Atomic bool *stopping; /* the owner of the listener is stopping */
	uint64_t next_session;        /* accept thread */
	uint64_t refused;             /* accept thread: connections refused since the last warning */
	uint64_t last_warn_us;        /* accept thread */

	/* The wake-ups of the connections that have feeds, under wake_mu. cap entries. */
	rr_mutex_t wake_mu;
	const rr_wakeup_t **wakes;
	size_t wake_count;
} rr_net_clients_t;

/* NULL on bad hooks or no memory. stopping outlives the result. */
rr_net_clients_t *rr_net_clients_create(const rr_net_client_hooks_t *hooks,
                                        const _Atomic bool *stopping);

/* Use new settings for connections adopted and frames served from now on. Any thread. */
void rr_net_clients_set_limits(rr_net_clients_t *cl, const rr_net_client_limits_t *lim);

/*
 * Serve an accepted client on a new thread, and take over a.conn. At max_connections the client
 * gets a TOO_MANY_CONNECTIONS error frame and the connection is closed. Accept thread only.
 */
void rr_net_clients_adopt(rr_net_clients_t *cl, rr_net_accepted_t *a);

/* Join every client thread. The threads end by themselves once the stopping flag is set. */
void rr_net_clients_destroy(rr_net_clients_t *cl);

/*
 * A client thread with feeds registers a wake-up, so that rr_net_clients_wake ends its wait at
 * once. The wake-up must stay valid until it is removed. RR_ERR_LIMIT when the table is full.
 */
rr_status_t rr_net_clients_wake_add(rr_net_clients_t *cl, const rr_wakeup_t *w);
void rr_net_clients_wake_remove(rr_net_clients_t *cl, const rr_wakeup_t *w);

/* Signal every registered wake-up. Safe from any thread. */
void rr_net_clients_wake(rr_net_clients_t *cl);

/* The thread of one client. Frees the connection when it ends. */
void *rr_net_client_main(void *arg);

#endif
