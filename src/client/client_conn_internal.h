/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RRC_CLIENT_CONN_INTERNAL_H
#define RRC_CLIENT_CONN_INTERNAL_H

#include <openssl/ssl.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/client/rr_client.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/socket.h"

#define RRC_TIMEOUT_MS_DEFAULT 10000u
#define RRC_REDIRECTS_DEFAULT 5u
#define RRC_RETRY_WAIT_MS 100u

/* The longest reply body that the library reads: it covers every reply it asks for. */
#define RRC_REPLY_MAX 1024u

struct rrc_conn {
	rr_socket_t sock;
	SSL_CTX *ctx;
	SSL *ssl;
	char *host;
	uint16_t port;
	char *cert_file;
	char *key_file;
	char *ca_file;
	char *server_id;
	uint32_t timeout_ms;
	uint32_t max_redirects;
	uint32_t next_id;
	int server_error;
	rrc_rejection_t rejection;
	rrc_server_info_t info;
};

/* Copy a string with rr_alloc. NULL in, NULL out. */
char *rrci_str_copy(const char *s);

/* Connect to c->host and c->port, run TLS and the hello. Closes the link on failure. */
rrc_status_t rrci_link_open(rrc_conn_t *c);
void rrci_link_close(rrc_conn_t *c);

/* Compare the URI names of the server certificate with c->server_id. */
rrc_status_t rrci_link_check_identity(const rrc_conn_t *c);

rrc_status_t rrci_link_send(rrc_conn_t *c, uint8_t type, const uint8_t *body, size_t len);

/*
 * Read one frame. A PING is answered and skipped. RRC_ERR_PROTOCOL for a bad frame or a body above
 * cap.
 */
rrc_status_t rrci_link_recv(rrc_conn_t *c, uint8_t *type, uint8_t *body, size_t cap, size_t *len);

/*
 * Send a request and read its reply. A REDIRECT moves the connection to the leader and sends the
 * request again. NO_LEADER waits and tries again. Any other ERROR gives RRC_ERR_SERVER. A reply
 * that is not of reply_type is RRC_ERR_PROTOCOL. The body starts with the request id.
 */
rrc_status_t rrci_request(rrc_conn_t *c, uint8_t type, const uint8_t *body, size_t len,
                          uint8_t reply_type, uint8_t *reply, size_t cap, size_t *reply_len);

/* A NODE_LIST_OK or GROUP_INFO member row as the public node row. */
void rrci_node_copy(const rr_net_node_row_t *r, rrc_node_t *out);

#endif
