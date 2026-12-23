/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RRC_CLIENT_CONN_INTERNAL_H
#define RRC_CLIENT_CONN_INTERNAL_H

#include <openssl/ssl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/client/rr_client.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/socket.h"

#define RRC_TIMEOUT_MS_DEFAULT 10000u
#define RRC_REDIRECTS_DEFAULT 5u

/* Each string is the library's own copy; NULL until set. */
struct rrc_options {
	char *host;
	char *cert_file;
	char *key_file;
	char *ca_file;
	char *server_id;
	uint32_t timeout_ms;    /* 0 means RRC_TIMEOUT_MS_DEFAULT */
	uint32_t max_redirects; /* 0: do not follow; a new object holds RRC_REDIRECTS_DEFAULT */
	uint16_t port;
};

struct rrc_topic_options {
	uint64_t max_message_bytes;
	uint64_t segment_bytes;
	uint64_t retention_ms;
	uint32_t partitions;
	uint8_t encryption;
	bool force;
	bool create_group;
	rr_net_ext_names_t exts;
	char group[RRC_TOPIC_NAME_MAX + 1]; /* "" for the default group */
};

struct rrc_topic_change {
	uint64_t retention_ms;
	uint64_t segment_bytes;
	uint32_t max_message_bytes;
	uint32_t mask; /* RRC_ALTER_* bits of the settings set */
	uint32_t expected_version;
};

struct rrc_topic_ext_change {
	uint32_t expected_version;
	bool force;
	rr_net_ext_names_t enable;
	rr_net_ext_names_t disable;
};

/* A row of an ACL batch. The strings are the library's own copies. */
typedef struct rrci_acl_row {
	char *principal;
	char *topic; /* "" for REMOVE_PRINCIPAL */
	uint8_t op;
	uint8_t actions;
} rrci_acl_row_t;

struct rrc_acl_batch {
	size_t count;
	rrci_acl_row_t row[RRC_ACL_BATCH_MAX];
};

typedef struct rrci_addr {
	uint16_t port;
	char host[RRC_NODE_HOST_MAX + 1];
} rrci_addr_t;

struct rrc_node_addrs {
	size_t count;
	rrci_addr_t addr[RRC_NODE_ADDRS_MAX];
};

struct rrc_found_settings {
	rr_net_settings_t values;
};

/*
 * The result that the last call gave by pointer. text holds its string: the group of a drop or the
 * text of an extension result.
 */
typedef struct rrci_result {
	union {
		rrc_topic_created_t created;
		rrc_topic_drop_info_t drop;
		rrc_topic_alter_info_t alter;
		rrc_topic_ext_info_t ext;
		rrc_ext_result_t ext_call;
		rrc_leader_transfer_t transfer;
		rrc_acl_changed_t acl;
		rrc_cluster_settings_t settings;
		rrc_found_joiner_t joiner;
	} u;
	char text[RRC_TOPIC_NAME_MAX + 1];
} rrci_result_t;

/*
 * rrc_found_prepare without its check of min_voters against voters: a joiner passes the settings
 * of a running cluster as they are.
 */
rrc_status_t rrci_found_prepare(rrc_conn_t *c, unsigned voters,
                                const rrc_found_settings_t *settings, const rrc_node_addrs_t *nodes,
                                uint32_t *digest);

/* The longest reply body that the library reads: it covers every reply it asks for. */
#define RRC_REPLY_MAX 1024u

/* A sent publish that has no answer yet. */
typedef struct rrci_pub_slot {
	uint64_t tag;
	uint32_t request_id;
} rrci_pub_slot_t;

/*
 * A receive buffer that grows in steps to the largest body read, at most RR_NET_CLIENT_BODY_MAX:
 * the header of a larger frame does not decode. Zero the struct to start.
 */
typedef struct rrci_buf {
	uint8_t *data;
	size_t cap;
} rrci_buf_t;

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
	bool reopen; /* the library closed the link: the next request or send opens it again */
	uint32_t next_id;
	uint64_t last_rx_us; /* when the last frame was read, PING and PONG included */
	int server_error;
	uint16_t version;             /* the protocol version of the open link */
	uint16_t last_version;        /* nonzero when version is deprecated: see rrc_conn_deprecated */
	rrc_versions_t node_versions; /* of the last RRC_ERR_VERSION, else {0, 0} */
	rrc_rejection_t rejection;    /* ext and text point at rej_ext and rej_text */
	char rej_ext[RRC_EXT_NAME_MAX + 1];
	char rej_text[RRC_EXT_TEXT_MAX];
	rrc_server_info_t info;
	rrci_pub_slot_t *pub_ring; /* pub_cap slots; pub_count from pub_head are unanswered */
	uint32_t pub_cap;
	uint32_t pub_head;
	uint32_t pub_count;
	uint32_t pub_lost; /* the first pub_lost of them are answered pub_lost_status */
	rrc_status_t pub_lost_status;
	int pub_lost_error; /* the RRC_SRV_* code when pub_lost_status is RRC_ERR_SERVER */
	rrci_buf_t pub_buf;
	rrc_publish_done_t pub_done; /* the answer the last rrc_publish_poll gave */
	uint16_t redirect_port;
	bool redirect_leads;
	uint32_t redirect_group; /* RRC_GROUP_NONE until a REDIRECT came */
	uint64_t redirect_term;
	char redirect_host[RR_NET_HOST_MAX + 1]; /* of the last REDIRECT got, else empty */
	rrci_result_t result;
};

/* Copy a string with rr_alloc. NULL in, NULL out. */
char *rrci_str_copy(const char *s);

/* Keep a REDIRECT as the last one this connection got. */
void rrci_redirect_keep(rrc_conn_t *c, const rr_net_redirect_t *r);

/* Connect to c->host and c->port, run TLS and the hello. Closes the link on failure. */
rrc_status_t rrci_link_open(rrc_conn_t *c);
void rrci_link_close(rrc_conn_t *c);

/* How long a close waits for the server to end the connection. A guess: the server ends at once. */
#define RRCI_END_WAIT_MS 1000u

/* Close a link that works: the server gets every frame that was sent. Then as rrci_link_close. */
void rrci_link_end(rrc_conn_t *c);

/* Compare the URI names of the server certificate with c->server_id. */
rrc_status_t rrci_link_check_identity(const rrc_conn_t *c);

rrc_status_t rrci_link_send(rrc_conn_t *c, uint8_t type, const uint8_t *body, size_t len);

/*
 * Read one frame. A PING is answered and skipped. RRC_ERR_PROTOCOL for a bad frame or a body above
 * cap.
 */
rrc_status_t rrci_link_recv(rrc_conn_t *c, uint8_t *type, uint8_t *body, size_t cap, size_t *len);

#define RRCI_BUF_STEP_BYTES (64u * 1024u)

/* The frame type rrci_link_recv_wait gives when no frame started in time. No frame has it. */
#define RRCI_NO_FRAME 0u

void rrci_buf_free(rrci_buf_t *b);

/*
 * Wait up to wait_ms for a frame to start, then read it whole into buf with the timeout of the
 * connection. RRC_OK with *type RRCI_NO_FRAME when none started. A PING is answered and skipped.
 * RRC_ERR_PROTOCOL for a bad frame or a body above the largest one, before the body is read.
 */
rrc_status_t rrci_link_recv_wait(rrc_conn_t *c, uint32_t wait_ms, rrci_buf_t *buf, uint8_t *type,
                                 size_t *len);

/*
 * Send a request and read its reply. A REDIRECT moves the connection to its target and sends the
 * request again; with max_redirects 0 it gives RRC_ERR_REDIRECT and keeps the link. A target that
 * cannot be opened gives the status of that open: the link is closed, the address stays the node
 * it was on, and the next request opens it again. An ERROR gives RRC_ERR_SERVER at once; one with
 * request id 0 also closes the link, and the next request opens it again. A reply that is not of
 * reply_type is RRC_ERR_PROTOCOL. The body starts with the request id.
 */
rrc_status_t rrci_request(rrc_conn_t *c, uint8_t type, const uint8_t *body, size_t len,
                          uint8_t reply_type, uint8_t *reply, size_t cap, size_t *reply_len);

/*
 * Check a publish as rrc_publish does and encode its PUBLISH body with request_id into *body, an
 * rr_alloc block for rr_free. RRC_ERR_ARG for a bad argument or a frame above max_frame_bytes.
 */
rrc_status_t rrci_publish_encode(const rrc_conn_t *c, const char *topic, const uint8_t *id,
                                 const void *key, size_t key_len, const void *value,
                                 size_t value_len, const rrc_header_t *headers, size_t header_count,
                                 uint32_t request_id, uint8_t **body, size_t *len);

/* A NODE_LIST_OK or GROUP_INFO member row as the public node row. */
/* Every field but host, which points into the list that holds the row. */
void rrci_node_copy(const rr_net_node_row_t *r, rrc_node_t *out);

#endif
