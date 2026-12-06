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
#include "ratchet/platform/socket.h"

/* Most intermediate CAs between a peer leaf and its trust anchor (OpenSSL verify depth). */
#define RR_NET_VERIFY_DEPTH 4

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

/* Certificate capture of a client listener (net_cert_internal.h). */
struct rr_net_cert_seen;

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
 * true when this side dialed and the peer acts as the TLS server. With seen, a chain that verifies
 * is captured for principal (it never changes the result).
 */
rr_status_t rr_net_tls_check_chain(const rr_net_tls_t *t, const SSL *ssl, rr_net_ca_t ca,
                                   bool peer_is_server, struct rr_net_cert_seen *seen,
                                   const char *principal);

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
 * Connect, run the TLS handshake with a timeout, check that the peer certificate carries the node
 * address host:port that was dialed (exact text), send a HELLO and read the HELLO of the peer: it
 * must name expect_id, and conn->peer_fresh is set from it. The link is non-blocking
 * when this returns.
 */
rr_status_t rr_net_conn_dial(const rr_net_tls_t *t, const char *host, uint16_t port,
                             int32_t expect_id, uint32_t my_id, bool my_fresh, uint32_t timeout_ms,
                             rr_net_conn_t **out);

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
 * frame. A HELLO is a node: the certificate must carry one node address,
 * and conn->peer_id, peer_fresh, peer_host and peer_port are set. This side answers with its own
 * HELLO (my_id, my_fresh). The caller checks the address against the peer that has that id. A
 * CLIENT_HELLO is a client, accepted only when allow_clients is set: the certificate must carry a
 * SPIFFE ID, which becomes the principal. Any other first frame, or a body above
 * RR_NET_CLIENT_PREAUTH_MAX, is refused. The link is non-blocking when this returns. A client chain
 * is captured into seen when it is not NULL.
 */
rr_status_t rr_net_conn_accept(const rr_net_tls_t *t, rr_socket_t sock, uint32_t my_id,
                               bool my_fresh, bool allow_clients, uint32_t timeout_ms,
                               struct rr_net_cert_seen *seen, rr_net_accepted_t *out);

void rr_net_conn_free(rr_net_conn_t *c);

typedef enum rr_net_io {
	RR_NET_IO_DONE = 0,   /* n bytes moved, maybe 0 */
	RR_NET_IO_WANT_READ,  /* wait until the socket is readable */
	RR_NET_IO_WANT_WRITE, /* wait until the socket is writable */
	RR_NET_IO_CLOSED      /* the link failed or the peer closed it */
} rr_net_io_t;

rr_net_io_t rr_net_conn_read(rr_net_conn_t *c, uint8_t *buf, size_t cap, size_t *n);
rr_net_io_t rr_net_conn_write(rr_net_conn_t *c, const uint8_t *buf, size_t len, size_t *n);

#endif
