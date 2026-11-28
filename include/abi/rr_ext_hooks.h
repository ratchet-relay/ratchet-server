#ifndef RR_EXT_HOOKS_H
#define RR_EXT_HOOKS_H

/*
 * Hooks of the extension API. Included by rr_ext.h: an extension includes only that header.
 *
 * A hook runs inline on the server thread where the event happens. It must be thread safe, must not
 * block for long, and must not call back into the server. The server cannot bound its cost.
 * before_<action> gets a mutable event and returns RR_EXT_CONTINUE or RR_EXT_REJECT. A field of an
 * event changes the server only where its comment says so. after_<action> gets a const event.
 * on_<event> reports a point in time with no start and end. A pointer in an event is valid only
 * during the call. No event holds payload bytes, key bytes or header values.
 * Several extensions: before hooks run in load order and the first reject stops the chain. After
 * and on hooks run for every extension. Each table is copied at registration.
 */

#include <stdint.h>

#define RR_EXT_CONTINUE 0
#define RR_EXT_REJECT 1

/* The result that after_accept sees. */
#define RR_EXT_ACCEPT_OK 0       /* the connection is served */
#define RR_EXT_ACCEPT_REJECTED 1 /* a before_accept hook rejected it */
#define RR_EXT_ACCEPT_AT_LIMIT 2 /* the node is at max_connections */
#define RR_EXT_ACCEPT_FAILED 3   /* the node could not start a thread for it */

/*
 * A client connection after its TLS handshake and before its session starts. No field changes the
 * server. A reject closes the connection with an ERROR frame (DENIED).
 */
typedef struct rr_ext_accept_event {
	uint32_t size;            /* bytes in this struct */
	uint32_t connections;     /* client connections in use, not counting this one */
	uint32_t max_connections; /* the limit of client connections */
	uint32_t reserved;
	uint64_t session_id;     /* 0 until the connection is accepted */
	uint64_t principal_hash; /* first 8 bytes of SHA-256 of the principal, little-endian */
	const char *principal;   /* SPIFFE ID of the client certificate */
	uint64_t start_us;       /* monotonic microseconds, set by the server before before_accept */
} rr_ext_accept_event_t;

/* A client connection that was accepted has ended. */
typedef struct rr_ext_disconnect_event {
	uint32_t size;        /* bytes in this struct */
	uint32_t established; /* 1 when the session started, 0 when the hello exchange failed */
	uint64_t session_id;
	uint64_t principal_hash;
	const char *principal;
	uint64_t start_us; /* when the connection was accepted */
	uint64_t end_us;   /* when it ended */
} rr_ext_disconnect_event_t;

typedef int (*rr_ext_before_accept_fn)(void *ext_ctx, rr_ext_accept_event_t *ev);
typedef void (*rr_ext_after_accept_fn)(void *ext_ctx, const rr_ext_accept_event_t *ev, int result,
                                       uint64_t end_us);
typedef void (*rr_ext_on_disconnect_fn)(void *ext_ctx, const rr_ext_disconnect_event_t *ev);

/*
 * The hooks of one extension. Set size to sizeof of this struct as the extension was built: a
 * server that knows fewer fields ignores the rest, and one that knows more sees NULL. A NULL entry
 * means the extension does not use that hook. New fields go at the end.
 */
typedef struct rr_ext_hooks {
	uint32_t size;
	void *ctx; /* the first argument of every hook */

	rr_ext_before_accept_fn before_accept;
	rr_ext_after_accept_fn after_accept;
	rr_ext_on_disconnect_fn on_disconnect;
} rr_ext_hooks_t;

#endif
