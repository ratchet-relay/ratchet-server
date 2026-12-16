/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_NET_CONN_INTERNAL_H
#define RR_NET_CONN_INTERNAL_H

#include <openssl/ssl.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/net/client.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/node_address.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/socket.h"

/* TLS settings shared by every link of a node. Read only after create. */
typedef struct rr_net_tls {
	SSL_CTX *ctx;
	X509_STORE *client_store; /* the CA that vouches for clients */
	X509_STORE *node_store;   /* the CA that vouches for nodes. NULL when it is the client CA */
	bool separate_node_ca;
} rr_net_tls_t;

/* A counted tls object. A reload swaps it: a dial or an accept holds a reference to its own. */
typedef struct rr_net_tls_ref {
	rr_net_tls_t tls;
	_Atomic uint32_t refs;
} rr_net_tls_ref_t;

/* The CA that must have signed the certificate of a peer. */
typedef enum rr_net_ca { RR_NET_CA_NODE = 1, RR_NET_CA_CLIENT = 2 } rr_net_ca_t;

/*
 * TLS 1.3 only, AES-256-GCM, a certificate on both sides. The handshake trusts ca (clients) and
 * node_ca (nodes); NULL or empty node_ca means one CA for both. RR_ERR_CRYPTO when OpenSSL
 * rejects a file.
 */
rr_status_t rr_net_tls_create(const char *cert, const char *key, const char *ca,
                              const char *node_ca, rr_net_tls_t *out);
void rr_net_tls_destroy(rr_net_tls_t *t);

/*
 * Check that the peer certificate of a finished handshake chains to the CA for that kind of peer.
 * The handshake alone accepts either CA. RR_ERR_DENIED when it does not chain. peer_is_server is
 * true when this side dialed and the peer acts as the TLS server.
 */
rr_status_t rr_net_tls_check_chain(const rr_net_tls_t *t, const SSL *ssl, rr_net_ca_t ca,
                                   bool peer_is_server);

/*
 * The node address in a certificate (see net/node_address.h). RR_ERR_NOT_FOUND when it has none,
 * RR_ERR_INVALID when it has more than one. host has RR_NODE_HOST_MAX + 1 bytes.
 */
rr_status_t rr_net_x509_node_address(X509 *cert, char *host, uint16_t *port);

/* One TLS link to one peer. The thread that serves the link owns it. */
typedef struct rr_net_conn {
	rr_socket_t sock;
	SSL *ssl;
	int32_t peer_id;
	bool peer_fresh; /* the peer said in its HELLO that it has applied nothing */
	char peer_host[RR_NODE_HOST_MAX + 1]; /* the node address in the peer certificate */
	uint16_t peer_port;
} rr_net_conn_t;

/*
 * Connect (connect_ms for each address), then run the handshake within handshake_ms in all: check
 * that the peer certificate carries the node address host:port that was dialed (exact text), send
 * a HELLO and read the HELLO of the peer: it must name expect_id, and conn->peer_fresh is set from
 * it. RR_ERR_TIMEOUT when the handshake ran out of time. A set *stop ends the wait (RR_ERR_IO).
 * The link is non-blocking when this returns.
 */
rr_status_t rr_net_conn_dial(const rr_net_tls_t *t, const char *host, uint16_t port,
                             int32_t expect_id, uint32_t my_id, bool my_fresh, uint32_t connect_ms,
                             uint32_t handshake_ms, const _Atomic bool *stop, rr_net_conn_t **out);

typedef enum rr_net_accept_kind {
	RR_NET_ACCEPT_NODE = 1,
	RR_NET_ACCEPT_CLIENT = 2
} rr_net_accept_kind_t;

/* The result of an accepted connection. conn belongs to the caller. */
typedef struct rr_net_accepted {
	rr_net_conn_t *conn;
	rr_net_accept_kind_t kind;
	rr_net_client_hello_t client; /* a client */
	char principal[RR_NET_PRINCIPAL_MAX];
} rr_net_accepted_t;

/*
 * Take over an accepted socket (closed on any failure), run the handshake and read the first
 * frame, within timeout_ms in all (RR_ERR_TIMEOUT after it; a set *stop ends the wait). A HELLO is
 * a node: the certificate must carry one node address, and conn->peer_id, peer_fresh, peer_host and
 * peer_port are set. This side answers with its own HELLO (my_id, my_fresh). The caller checks the
 * address against the peer that has that id. A CLIENT_HELLO is a client, accepted only when
 * allow_clients is set: the certificate must carry a SPIFFE ID, which becomes the principal. Any
 * other first frame, or a body above RR_NET_CLIENT_PREAUTH_MAX, is refused. The link is
 * non-blocking when this returns.
 */
rr_status_t rr_net_conn_accept(const rr_net_tls_t *t, rr_socket_t sock, uint32_t my_id,
                               bool my_fresh, bool allow_clients, uint32_t timeout_ms,
                               const _Atomic bool *stop, rr_net_accepted_t *out);

void rr_net_conn_free(rr_net_conn_t *c);

typedef enum rr_net_io {
	RR_NET_IO_DONE = 0,   /* n bytes moved, maybe 0 */
	RR_NET_IO_WANT_READ,  /* wait until the socket is readable */
	RR_NET_IO_WANT_WRITE, /* wait until the socket is writable */
	RR_NET_IO_CLOSED      /* the link failed or the peer closed it */
} rr_net_io_t;

rr_net_io_t rr_net_conn_read(rr_net_conn_t *c, uint8_t *buf, size_t cap, size_t *n);
rr_net_io_t rr_net_conn_write(rr_net_conn_t *c, const uint8_t *buf, size_t len, size_t *n);

/*
 * A handshake run as steps on a non-blocking socket, for a dialed node or an accepted connection.
 * The caller owns it and keeps tls (and an accept's result) alive until the handshake ends. It
 * reads no clock: the caller owns the deadline.
 */
typedef struct rr_net_hs {
	rr_net_conn_t *conn;         /* NULL once taken or ended */
	const rr_net_tls_t *tls;     /* the TLS objects the connection was made with */
	rr_net_accepted_t *accepted; /* accept side: where the result goes */
	uint32_t my_id;
	int32_t expect_id; /* dial side: the node that was dialed */
	uint16_t port;     /* dial side: the port that was dialed */
	uint8_t phase;
	uint8_t pos; /* bytes of buf moved in this phase */
	bool dial;
	bool my_fresh;
	bool allow_clients;
	uint8_t buf[RR_NET_FRAME_HEADER_BYTES + RR_NET_HELLO_BYTES];
	char host[RR_NODE_HOST_MAX + 1]; /* dial side: the host that was dialed */
} rr_net_hs_t;

/* Take a connected socket (closed on a failure) and make it non-blocking. */
rr_status_t rr_net_hs_start_dial(rr_net_hs_t *h, const rr_net_tls_t *t, rr_socket_t sock,
                                 const char *host, uint16_t port, int32_t expect_id, uint32_t my_id,
                                 bool my_fresh);

/* Take an accepted socket (closed on a failure) and make it non-blocking. out is cleared. */
rr_status_t rr_net_hs_start_accept(rr_net_hs_t *h, const rr_net_tls_t *t, rr_socket_t sock,
                                   uint32_t my_id, bool my_fresh, bool allow_clients,
                                   rr_net_accepted_t *out);

/*
 * Run until the handshake is done or the socket would block. RR_OK with *want RR_NET_IO_DONE: done;
 * with RR_NET_IO_WANT_READ or _WANT_WRITE: call again when the socket is ready for it. Any other
 * status: the handshake failed and the connection is freed. A client certificate refused on the
 * accept side gets its alert, then the step waits (WANT_READ) until the peer closes and fails.
 */
rr_status_t rr_net_hs_step(rr_net_hs_t *h, rr_net_io_t *want);

/* The connection of a finished handshake, which the caller now owns. NULL before it finished. */
rr_net_conn_t *rr_net_hs_take(rr_net_hs_t *h);

/* End a handshake that did not finish and free its connection. Safe after a take or a failure. */
void rr_net_hs_end(rr_net_hs_t *h);

#endif
