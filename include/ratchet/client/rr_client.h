/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RRC_CLIENT_H
#define RRC_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The Ratchet client library (librr_client). A connection is blocking and one thread uses it at a
 * time. The library does not ignore SIGPIPE: a program that writes to a closed connection must do
 * that itself.
 *
 * Versions: the library file carries the minor while the major is 0 (librr_client.so.0.1,
 * librr_client.0.1.dylib) and only the major from 1.0, so a program linked against 0.1 loads only
 * a 0.1.x library. A patch release never changes the size or the members of a public struct, and
 * never changes or removes a function; it may add one.
 *
 * Structs: a caller never allocates, copies or indexes a struct of this header, except
 * rrc_header_t. Inputs are opaque objects made by a _new function and filled by setters; results
 * come from the library by pointer, and each call says how long one stays valid; a list is read
 * with _count and _at. A minor release may add members at the end of a public struct, so read the
 * fields you need and never rely on its size. rrc_header_t never changes: callers build arrays of
 * it and pass one to rrc_message_header and rrc_sample_header.
 *
 * Threads: the library starts no thread and keeps no mutable state outside a connection or a
 * consumer, apart from atomic counters of the memory it uses. Different connections and consumers
 * may be used from different threads at the same time. One connection or consumer may move between
 * threads, and the caller makes sure that only one call runs on it at a time.
 *
 * OpenSSL errors: the library empties the calling thread's OpenSSL error queue before each TLS
 * call and when it closes a link. A caller that uses OpenSSL on the same thread reads its own
 * errors before it calls the library.
 */

/*
 * RRC_VERSION_MAJOR, RRC_VERSION_MINOR, RRC_VERSION_PATCH and RRC_VERSION_DEV, written by the
 * build. RRC_VERSION_DEV is 1 for a build of main or of a release branch between releases.
 */
#include "ratchet/client/rr_client_version.h"

/* The bit of a packed version that marks a development build, which no release accepts. */
#define RRC_VERSION_DEV_FLAG 0x80000000u

/*
 * The header's version, packed as rrc_version() packs the library's: major in bits 16-30, minor in
 * bits 8-15, patch in bits 0-7, and RRC_VERSION_DEV_FLAG for a development build.
 */
#define RRC_VERSION                                                                                \
	((RRC_VERSION_DEV ? RRC_VERSION_DEV_FLAG : 0u) | ((uint32_t) RRC_VERSION_MAJOR << 16) |        \
	 ((uint32_t) RRC_VERSION_MINOR << 8) | (uint32_t) RRC_VERSION_PATCH)

/*
 * The version the loaded library was built as, packed as RRC_VERSION. It takes no arguments,
 * allocates nothing and is safe from any thread, so a program that loads the library at runtime
 * can call it first and refuse a library it was not written for. A patch release never changes the
 * size or the members of a public struct, so a program written for a release accepts the same major
 * and minor with the dev flag clear. A linked program needs no check: the file name carries the
 * minor. A development build has changing structs: a program accepts
 * one only when it was built from the same commit (compare rrc_version_string()).
 */
uint32_t rrc_version(void);

/*
 * The version as text, for people: "0.1.1" for a release, "0.1.0-dev+<commit>" for a release
 * branch between releases, "0.1-dev+<commit>" for main (the line it grew from, not the next
 * release). A build without git has no "+<commit>". Decide compatibility on rrc_version(), never
 * by parsing this. A constant: nothing to free, safe from any thread.
 */
const char *rrc_version_string(void);

typedef enum rrc_status {
	RRC_OK = 0,
	RRC_ERR_ARG = -1,       /* a bad argument: nothing was sent */
	RRC_ERR_NOMEM = -2,     /* an allocation failed */
	RRC_ERR_IO = -3,        /* connect, read or write failed, or the peer closed */
	RRC_ERR_TIMEOUT = -4,   /* connect, read or write took longer than timeout_ms */
	RRC_ERR_TLS = -5,       /* TLS files or handshake failed, or the node refused the certificate */
	RRC_ERR_PROTOCOL = -6,  /* the server sent a frame that the library does not accept */
	RRC_ERR_SERVER = -7,    /* the server refused: see rrc_last_server_error */
	RRC_ERR_REDIRECTS = -8, /* still redirected after max_redirects redirects */
	RRC_ERR_IDENTITY = -9,  /* the server certificate does not carry the expected server_id */
	RRC_ERR_REJECTED = -10, /* a validate hook of an extension rejected a publish */
	RRC_ERR_ENDED = -11,    /* the subscription ended for good: see rrc_consumer_server_error */
	RRC_ERR_FULL = -12,     /* max_in_flight publishes are unanswered: nothing was sent */
	RRC_ERR_PENDING = -13,  /* sent publishes are unanswered: poll them; nothing was sent */
	RRC_ERR_REDIRECT = -14, /* a node named another and it was not followed: rrc_redirect_target */
	RRC_ERR_VERSION = -15   /* the node and this library share no client protocol version */
} rrc_status_t;

/* The codes of an ERROR frame. A code that is not listed here is passed through as a number. */
typedef enum rrc_server_error {
	RRC_SRV_NONE = 0,
	RRC_SRV_BAD_REQUEST = 1,
	RRC_SRV_DENIED = 2,
	RRC_SRV_TOPIC_EXISTS = 3,
	RRC_SRV_NO_LEADER = 4, /* retry: no leader is known; the request was not taken */
	RRC_SRV_TOO_MANY_CONNECTIONS = 5,
	RRC_SRV_BUSY = 6, /* retry: the request was not taken (never logged, or its entry was cut) */
	RRC_SRV_INTERNAL = 7,
	RRC_SRV_ACL_VERSION = 8,
	RRC_SRV_NOT_FOUND = 9,
	RRC_SRV_LIMIT = 10,
	RRC_SRV_UNKNOWN_TOPIC = 11,
	RRC_SRV_MESSAGE_TOO_LARGE = 12,
	RRC_SRV_TXN_TOO_LARGE = 13,
	RRC_SRV_TXN_ABORTED = 14,
	RRC_SRV_TXN_UNKNOWN = 15,
	RRC_SRV_TXN_COMMITTED = 16,
	RRC_SRV_UNKNOWN_SUBSCRIPTION = 17,
	RRC_SRV_CURSOR_BEHIND_RETENTION = 18,
	RRC_SRV_TOPIC_DELETED = 19,
	RRC_SRV_TOPIC_VERSION = 20,    /* the topic settings changed: read them and try again */
	RRC_SRV_CONFIRM_REQUIRED = 21, /* the change loses something and was not confirmed */
	RRC_SRV_CONFLICT = 22,         /* a prepare holds a message id that is already taken */
	RRC_SRV_EXT_MISSING = 23,      /* an extension is not loaded on a node */
	RRC_SRV_EXT_UNKNOWN_OP = 24,   /* no such extension or op, or not enabled on the topic */
	RRC_SRV_EXT_FAILED = 25, /* an extension of the topic failed on this node: publishes refused */
	/*
	 * This node takes no clients without admin or monitor: try another. On an open connection the
	 * node closed the link with it, and the next call opens it again.
	 */
	RRC_SRV_NOT_ACCEPTING = 26,
	RRC_SRV_MEMBER_EXISTS = 27,      /* the node is already a member */
	RRC_SRV_NOT_MEMBER = 28,         /* the node is not a member */
	RRC_SRV_NOT_CAUGHT_UP = 29,      /* retry later: the node has not caught up with the log */
	RRC_SRV_MEMBER_IS_LEADER = 30,   /* the leader cannot be removed: retry after another leads */
	RRC_SRV_MEMBER_ID_CONFLICT = 31, /* another member has the node id of this address */
	RRC_SRV_FORMING = 32,            /* retry later: the node waits to be founded */
	RRC_SRV_NOT_FORMING = 33,        /* a FOUND request to a node that is already a member */
	RRC_SRV_SELF_NOT_IN_LIST = 34,   /* the address of the node is not in the member list */
	RRC_SRV_FOUND_MISMATCH = 35,     /* FOUND_COMMIT without a held list, or another list */
	RRC_SRV_MIN_VOTERS_FLOOR = 36,   /* the removal would leave fewer voters than min_voters */
	RRC_SRV_MIN_VOTERS_ABOVE = 37,   /* min_voters above the voters: add-node first */
	RRC_SRV_TXN_GROUPS = 38,         /* the topics of a transaction are in two groups */
	RRC_SRV_GROUP_EXISTS = 39,       /* the name of a new group is taken */
	RRC_SRV_NOT_VOTER = 40,          /* the node is a member of the group without a vote */
	RRC_SRV_NO_CANDIDATE = 41,       /* no other voter of the group is healthy and caught up */
	RRC_SRV_FOUNDED = 42,            /* retry later: the node saved its member list and restarts */
	RRC_SRV_STOPPING = 43, /* retry elsewhere: the node stops; the request was not taken */
	RRC_SRV_STANDBY = 44 /* seek later: another consumer is active, or this one has no lease yet */
} rrc_server_error_t;

typedef struct rrc_conn rrc_conn_t;

/*
 * The options of a connection. A connect reads them and never changes them, so one object may
 * serve many connects, on several threads, while no thread sets it. Each setter copies its
 * strings, returns RRC_ERR_ARG for a NULL object or a bad value and RRC_ERR_NOMEM when a copy
 * fails, and keeps the old value then.
 */
typedef struct rrc_options rrc_options_t;

/* A new object with no node and no TLS files, and every limit at its default. */
rrc_status_t rrc_options_new(rrc_options_t **out);

/* Safe with NULL. */
void rrc_options_free(rrc_options_t *opts);

/* The node to connect to: a name or an address of 1 to RRC_NODE_HOST_MAX bytes, a port not 0. */
rrc_status_t rrc_options_set_node(rrc_options_t *opts, const char *host, uint16_t port);

/*
 * The client certificate (PEM, its SPIFFE ID is the principal), its key and the CA that signed
 * the server certificates. Each is a path that is not empty.
 */
rrc_status_t rrc_options_set_tls(rrc_options_t *opts, const char *cert_file, const char *key_file,
                                 const char *ca_file);

/*
 * The SPIFFE ID every node must present, or a prefix that ends in '*', of 1 to
 * RRC_ACL_PRINCIPAL_MAX bytes; NULL checks only the chain, as a new object does. A redirect
 * reaches other nodes, so use a prefix when more than one node can answer.
 */
rrc_status_t rrc_options_set_server_id(rrc_options_t *opts, const char *server_id);

/*
 * Connect, read and write, 0 means 10,000. A request with no reply by then returns
 * RRC_ERR_TIMEOUT: its outcome is unknown, the link is closed, and the next call opens it again
 * to the same node. A redirect whose target cannot be opened returns the status of that open,
 * RRC_ERR_TIMEOUT included: the request was not taken, the link is closed, and the next call opens
 * it again to the node the connection was on.
 */
rrc_status_t rrc_options_set_timeout_ms(rrc_options_t *opts, uint32_t timeout_ms);

/*
 * The redirects one request follows; a new object holds 5. 0 does not follow: a REDIRECT gives
 * RRC_ERR_REDIRECT, the link stays open, and rrc_redirect_target names the node. A followed
 * redirect whose target cannot be opened ends the request with that failure:
 * rrc_redirect_target names the target, and rrc_peer_host the node the connection was on.
 */
rrc_status_t rrc_options_set_max_redirects(rrc_options_t *opts, uint32_t max_redirects);

typedef struct rrc_server_info {
	uint64_t session_id;
	uint32_t max_message_bytes;
	uint32_t max_frame_bytes;
	uint32_t txn_max_bytes;
	uint32_t txn_max_messages;
	uint32_t txn_timeout_ms;
	uint32_t max_in_flight; /* requests the server reads before the client must read a reply */
} rrc_server_info_t;

#define RRC_ENC_DEFAULT 0u
#define RRC_ENC_ON 1u
#define RRC_ENC_OFF 2u

#define RRC_RETENTION_DEFAULT 0u
#define RRC_RETENTION_FOREVER UINT64_MAX

#define RRC_EXT_NAME_MAX 63u
#define RRC_EXTS_MAX 8u

/*
 * The input objects below (topic options, topic change, extension change, ACL batch, node
 * addresses, founding settings) follow the rules of rrc_options_t: a call reads one and never
 * changes it, so one object may serve many calls while no thread sets it. Each setter copies its
 * strings, returns RRC_ERR_ARG for a NULL object or a bad value and keeps the old value then.
 *
 * A result that a call gives by pointer (const rrc_<x>_t **out) lives in the connection: it stays
 * valid until the next request on that connection or rrc_close. *out is NULL when the call fails.
 * out may be NULL. The library may add fields at the end of these structs, so never copy one by
 * value into storage of your own size: read the fields you need.
 */

/*
 * The settings of a new topic. A new object takes every default of the server ([topic_defaults]),
 * the default group and no extension, as a NULL object does.
 */
typedef struct rrc_topic_options rrc_topic_options_t;

rrc_status_t rrc_topic_options_new(rrc_topic_options_t **out);

/* Safe with NULL. */
void rrc_topic_options_free(rrc_topic_options_t *opts);

/* 0 takes the default of the server. */
rrc_status_t rrc_topic_options_set_partitions(rrc_topic_options_t *opts, uint32_t partitions);
rrc_status_t rrc_topic_options_set_max_message_bytes(rrc_topic_options_t *opts, uint64_t bytes);
rrc_status_t rrc_topic_options_set_segment_bytes(rrc_topic_options_t *opts, uint64_t bytes);

/* RRC_RETENTION_DEFAULT or RRC_RETENTION_FOREVER, or a time. */
rrc_status_t rrc_topic_options_set_retention_ms(rrc_topic_options_t *opts, uint64_t retention_ms);

/* RRC_ENC_DEFAULT, RRC_ENC_ON or RRC_ENC_OFF. */
rrc_status_t rrc_topic_options_set_encryption(rrc_topic_options_t *opts, uint8_t encryption);

/*
 * Enable an extension with the topic, in one entry with the create: it is all or nothing. A name
 * of 1 to RRC_EXT_NAME_MAX bytes, at most RRC_EXTS_MAX names. A node that lacks one fails the
 * create with RRC_SRV_EXT_MISSING. A node that has not reported its extensions yet to a cluster
 * leader elected less than 3 seconds ago fails it with RRC_SRV_BUSY: retry.
 */
rrc_status_t rrc_topic_options_add_extension(rrc_topic_options_t *opts, const char *name);

/* Not 0: skip the check that every node has the extensions. */
rrc_status_t rrc_topic_options_set_force(rrc_topic_options_t *opts, int force);

/*
 * The data group of the topic; it cannot change later. NULL is the default group, and then create
 * must be 0. create not 0 makes the group with the topic.
 */
rrc_status_t rrc_topic_options_set_group(rrc_topic_options_t *opts, const char *group, int create);

typedef struct rrc_topic_created {
	uint32_t topic_id;
	uint64_t log_index;
} rrc_topic_created_t;

#define RRC_TOPIC_NAME_MAX 255u

/*
 * The settings of a topic and a snapshot of its size, read through rrc_topic_list_at. The strings
 * belong to the list.
 */
typedef struct rrc_topic_info {
	const char *name;
	const char *group;             /* the data group of the topic */
	const char *const *extensions; /* the enabled extensions; NULL when extension_count is 0 */
	size_t extension_count;        /* at most RRC_EXTS_MAX */
	uint64_t segment_bytes;
	uint64_t retention_ms; /* 0 keeps for ever */
	uint64_t messages;     /* held now: a snapshot, not exact */
	uint32_t topic_id;
	uint32_t partitions;
	uint32_t max_message_bytes;
	uint32_t settings_version; /* starts at 1, goes up with each change of the settings */
	uint32_t ext_version;      /* starts at 1, goes up with each change of the extensions */
	uint8_t encrypted;         /* 0 or 1 */
} rrc_topic_info_t;

/* A list of topics that the caller owns: rrc_topic_list_free releases it. */
typedef struct rrc_topic_list rrc_topic_list_t;

#define RRC_ACL_PUBLISH 1u
#define RRC_ACL_CONSUME 2u
#define RRC_ACL_ADMIN 4u
#define RRC_ACL_MONITOR 8u
/* The principal pattern has the length of a SPIFFE ID (2048 bytes, the SPIFFE specification limit).
 */
#define RRC_ACL_PRINCIPAL_MAX 2048u
#define RRC_ACL_TOPIC_MAX 256u
#define RRC_ACL_BATCH_MAX 64u

/* Operations of a row in a batch of rule changes. */
#define RRC_ACL_ADD 1u              /* add the actions to the rule, make it when new */
#define RRC_ACL_REMOVE 2u           /* take the actions away, delete a rule that has none left */
#define RRC_ACL_REMOVE_PRINCIPAL 3u /* delete every rule of the principal pattern (exact match) */

/*
 * A principal and a topic are a value or a prefix that ends in '*'. Read through rrc_acl_list_at:
 * the strings belong to the list.
 */
typedef struct rrc_acl_rule {
	const char *principal;
	const char *topic;
	uint8_t actions; /* RRC_ACL_* bits */
} rrc_acl_rule_t;

/* A list of ACL rules that the caller owns: rrc_acl_list_free releases it. */
typedef struct rrc_acl_list rrc_acl_list_t;

/* A batch of 1 to RRC_ACL_BATCH_MAX rule changes for rrc_acl_change. */
typedef struct rrc_acl_batch rrc_acl_batch_t;

rrc_status_t rrc_acl_batch_new(rrc_acl_batch_t **out);

/* Safe with NULL. */
void rrc_acl_batch_free(rrc_acl_batch_t *batch);

/*
 * Add a row. op is RRC_ACL_ADD, RRC_ACL_REMOVE or RRC_ACL_REMOVE_PRINCIPAL. A principal and a
 * topic are a value or a prefix that ends in '*', of at most RRC_ACL_PRINCIPAL_MAX and
 * RRC_ACL_TOPIC_MAX bytes. ADD and REMOVE need a topic and actions (RRC_ACL_* bits); a
 * REMOVE_PRINCIPAL row takes only the principal: topic NULL or "" and actions 0. RRC_ERR_ARG for
 * a row that breaks these rules or one above RRC_ACL_BATCH_MAX, RRC_ERR_NOMEM when a copy fails.
 */
rrc_status_t rrc_acl_batch_add(rrc_acl_batch_t *batch, uint8_t op, const char *principal,
                               const char *topic, uint8_t actions);

typedef struct rrc_acl_changed {
	uint64_t version;   /* the version of the table after the change */
	uint64_t log_index; /* 0 when the batch changed nothing and no entry was written */
} rrc_acl_changed_t;

/*
 * Open a TLS 1.3 connection and do the hello. On success *out is the connection. RRC_ERR_ARG when
 * opts is NULL or has no node or no TLS files.
 */
rrc_status_t rrc_connect(const rrc_options_t *opts, rrc_conn_t **out);

/* A range of client protocol versions, each major << 8 | minor (release 0.1 is 1). 0 is unknown. */
typedef struct rrc_versions {
	uint16_t min;
	uint16_t max;
} rrc_versions_t;

/*
 * As rrc_connect, and when the node refuses the hello (RRC_ERR_SERVER) *server_error is its code:
 * RRC_SRV_STOPPING (the node stops: nothing was taken, connect again later or elsewhere) or
 * RRC_SRV_NOT_ACCEPTING (it has as many clients as it takes). Else RRC_SRV_NONE. On
 * RRC_ERR_VERSION *node_versions is the range the node speaks: {0, max} when it named only its
 * highest, which is below this library's lowest. Else {0, 0}. Either pointer may be NULL.
 */
rrc_status_t rrc_connect_ex(const rrc_options_t *opts, rrc_conn_t **out, int *server_error,
                            rrc_versions_t *node_versions);

/* The client protocol versions this library speaks: those of the loaded library, not the header. */
void rrc_protocol_versions(rrc_versions_t *out);

/*
 * Change the connect, read and write limit of the connection, as rrc_options_set_timeout_ms; 0
 * means 10,000. It takes effect at once, also on an open link. RRC_ERR_ARG for a NULL conn,
 * RRC_ERR_IO when the socket refuses the limit.
 */
rrc_status_t rrc_set_timeout(rrc_conn_t *conn, uint32_t timeout_ms);

/*
 * Safe with NULL. On a connection that works, the close ends the TLS session and waits until the
 * server has ended the connection too, for at most one second (less when the timeout of the
 * connection is shorter): the server gets every frame that was sent before the close.
 */
void rrc_close(rrc_conn_t *conn);

const rrc_server_info_t *rrc_server_info(const rrc_conn_t *conn);

/*
 * The code of the last RRC_ERR_SERVER on this connection, else RRC_SRV_NONE. A request is sent once
 * (again only to follow a redirect): every refusal returns at once, and a retry is the caller's.
 */
int rrc_last_server_error(const rrc_conn_t *conn);

/*
 * The node range of the last RRC_ERR_VERSION on this connection, given when a request opened the
 * link again (as rrc_connect_ex gives it), else {0, 0}.
 */
void rrc_last_node_versions(const rrc_conn_t *conn, rrc_versions_t *out);

/*
 * 1 when the protocol version of the open link is deprecated: nodes from a later release refuse
 * it. *last_version (NULL ok) is then the first release of the last major that still accepts it
 * (2 is 0.2, 0x0200 every 2.x). Else 0 and *last_version 0. Each open of the link sets it again.
 */
int rrc_conn_deprecated(const rrc_conn_t *conn, uint16_t *last_version);

/*
 * 1 for RRC_ERR_SERVER with RRC_SRV_BUSY, RRC_SRV_STOPPING or RRC_SRV_NO_LEADER, else 0: the
 * server did not take the request, so sending it again cannot apply it twice (a seek or subscribe
 * start answered BUSY may have been taken, but it sets an absolute place: repeating it is safe).
 * Pure: it sleeps and sends nothing. The caller picks the wait; after STOPPING it connects again.
 */
int rrc_not_taken(rrc_status_t status, int server_error);

/* The node that the connection is on now. It changes when a request follows a redirect. */
const char *rrc_peer_host(const rrc_conn_t *conn);
uint16_t rrc_peer_port(const rrc_conn_t *conn);

/* Fixed text for a status or a server error code. Never NULL. */
const char *rrc_strerror(rrc_status_t status);
const char *rrc_server_strerror(int code);

/*
 * Create a topic. Needs admin on the name. opts may be NULL. The request follows a redirect to the
 * leader. Server errors for a group: RRC_SRV_NOT_FOUND (no such group), RRC_SRV_GROUP_EXISTS,
 * RRC_SRV_LIMIT (the cluster has max_groups data groups).
 */
rrc_status_t rrc_topic_create(rrc_conn_t *conn, const char *name, const rrc_topic_options_t *opts,
                              const rrc_topic_created_t **out);

/*
 * List the topics that the principal may see: those with at least one of publish, consume or admin
 * on them. pattern is NULL, "" or "*" for every such topic, an exact name, or a prefix that ends in
 * '*'. Any node answers. On success *out is a list in topic id order, possibly empty, that the
 * caller frees with rrc_topic_list_free; it outlives the next request and rrc_close. On failure
 * *out is NULL. The sizes are a snapshot, and a list that changes length during the read is read
 * again: RRC_ERR_SERVER with RRC_SRV_BUSY when it keeps changing.
 */
rrc_status_t rrc_topic_list(rrc_conn_t *conn, const char *pattern, rrc_topic_list_t **out);

/* 0 for NULL. */
size_t rrc_topic_list_count(const rrc_topic_list_t *list);

/* Valid until the list is freed. NULL for a NULL list or i at or past the count. */
const rrc_topic_info_t *rrc_topic_list_at(const rrc_topic_list_t *list, size_t i);

/*
 * Sort the list by name, in place. A pointer that rrc_topic_list_at gave before points at another
 * topic after. Safe with NULL.
 */
void rrc_topic_list_sort_by_name(rrc_topic_list_t *list);

/* Safe with NULL. */
void rrc_topic_list_free(rrc_topic_list_t *list);

/*
 * What a drop of a topic removes, or removed. The counts are a snapshot taken just before the drop.
 * consumers counts the active consumers of the whole group. staged_txns counts the open
 * transactions on the leader with a message for the topic: a drop rolls them back. prepared_txns
 * counts the prepared transactions with a message for the topic: a drop aborts them. acl_rules
 * counts the rules whose topic pattern is exactly the name: a drop removes them.
 */
typedef struct rrc_topic_drop_info {
	uint32_t topic_id;
	uint32_t partitions;
	uint64_t messages;
	uint64_t bytes; /* the size of the segment files on the leader */
	uint32_t acl_rules;
	uint32_t consumers;
	uint32_t cursors;
	uint32_t staged_txns;
	uint32_t prepared_txns;
	uint64_t log_index;   /* the entry of a drop, 0 for a dry run */
	const char *group;    /* the data group that goes with its last topic, "" when it stays */
	uint64_t group_bytes; /* all files of that group on the node that answered */
	int not_hosted;       /* that node does not run the group: the counts above are 0, not read */
} rrc_topic_drop_info_t;

/*
 * Drop a topic and all its data, or with dry_run not 0 only read what a drop would remove. Needs
 * admin on the name. The request follows a redirect to the leader. A drop returns after the leader
 * has applied it: open subscriptions of the topic end with the error TOPIC_DELETED. A drop cannot
 * be undone. It aborts the open and prepared transactions of the topic: when the node that serves
 * it knows of one, it fails with the server error CONFIRM_REQUIRED unless abort_transactions is not
 * 0. A dry run ignores abort_transactions. A transaction that starts while the drop runs can still
 * be aborted without that error.
 */
rrc_status_t rrc_topic_drop(rrc_conn_t *conn, const char *name, int dry_run, int abort_transactions,
                            const rrc_topic_drop_info_t **out);

#define RRC_ID_BYTES 16u

/*
 * The server's header rules: names are 1 to 32 bytes of [A-Za-z0-9._-], none repeated in any
 * case. Write names in lower case.
 */
#define RRC_HEADER_NAME_MAX 32u
#define RRC_HEADER_VALUE_MAX 512u
#define RRC_HEADERS_MAX 8u             /* the most headers a client may publish on one message */
#define RRC_HEADER_BROKER_PREFIX "rr." /* in any case of its letters: the broker's names */

/*
 * A message header. In a consumed message the name is not NUL-terminated. This struct never
 * changes, like struct iovec: callers may build arrays of it.
 */
typedef struct rrc_header {
	const char *name;
	size_t name_len;
	const uint8_t *value; /* NULL when value_len is 0 */
	size_t value_len;
} rrc_header_t;

/* Results of rrc_publish for a message that the server accepted. */
#define RRC_PUBLISH_OK 0
#define RRC_PUBLISH_CONFLICT 1 /* the id was published before: the first message stays */

/*
 * Publish one message to a topic outside a transaction and wait until it is committed. Needs
 * publish on the topic. id is the 16-byte message id (idempotency key) that the publisher
 * supplies. It must not be all zero. A repeat of an id is not an error: *result is
 * RRC_PUBLISH_CONFLICT. key and value may be empty (NULL with length 0). headers may be NULL with
 * header_count 0; they are sent in their order. A header that breaks a rule of the server is
 * RRC_ERR_ARG and nothing is sent: more than RRC_HEADERS_MAX headers, a name that is empty, above
 * RRC_HEADER_NAME_MAX, has a byte outside [A-Za-z0-9._-], starts with RRC_HEADER_BROKER_PREFIX in
 * any case or repeats an earlier name in any case ("Trace-Id" repeats "trace-id"), a value above
 * RRC_HEADER_VALUE_MAX, or a NULL name or value with a length. A message above the server limits is
 * RRC_ERR_ARG when it cannot fit in a frame, else RRC_ERR_SERVER with RRC_SRV_MESSAGE_TOO_LARGE.
 * Header bytes do not count against the topic's maximum message size. RRC_SRV_BUSY, for example
 * while a leader transfer runs, means the message was not stored: publish it again with the same
 * id. The request follows a redirect to the leader. result may be NULL.
 */
rrc_status_t rrc_publish(rrc_conn_t *conn, const char *topic, const uint8_t *id, const void *key,
                         size_t key_len, const void *value, size_t value_len,
                         const rrc_header_t *headers, size_t header_count, int *result);

/*
 * Publish without waiting: rrc_publish_send writes one PUBLISH and returns, and rrc_publish_poll
 * gives the answers later, in send order. Each answer still comes after the commit, as for
 * rrc_publish. A connection with sent publishes unanswered refuses every other request with
 * RRC_ERR_PENDING and sends nothing: poll until rrc_publish_pending is 0. rrc_close drops the
 * answers that were not polled.
 */

/* The answer to one sent publish. The library owns it: read it by pointer. Members only grow. */
typedef struct rrc_publish_done {
	uint64_t tag;         /* the tag given to rrc_publish_send */
	int status;           /* RRC_OK, or why the message may not be stored: see below */
	int result;           /* RRC_PUBLISH_OK or RRC_PUBLISH_CONFLICT when status is RRC_OK */
	int server_error;     /* the RRC_SRV_* code when status is RRC_ERR_SERVER */
	uint32_t reject_code; /* the extension's code when status is RRC_ERR_REJECTED */
} rrc_publish_done_t;

/*
 * Send one message as rrc_publish does, with the same checks (RRC_ERR_ARG, nothing sent), and
 * return once it is written. tag comes back in its answer. RRC_ERR_FULL when max_in_flight of
 * rrc_server_info are unanswered. A closed link is opened again only when no publish is
 * unanswered. A write that fails or times out closes the link: this message is not sent, and every
 * unanswered one is answered with that status.
 */
rrc_status_t rrc_publish_send(rrc_conn_t *conn, const char *topic, const uint8_t *id,
                              const void *key, size_t key_len, const void *value, size_t value_len,
                              const rrc_header_t *headers, size_t header_count, uint64_t tag);

/*
 * Give the next answer, in send order, in *out. Waits up to wait_ms for it; returns at once when
 * none is unanswered. *out is NULL when no answer came. The answer stays valid until the next
 * rrc_publish_poll or rrc_close; sends and other calls on the connection leave it. Statuses of an
 * answer: RRC_ERR_SERVER (server_error), RRC_ERR_REJECTED (reject_code; the extension and text are
 * rrc_last_rejection), RRC_ERR_REDIRECT (the node is rrc_redirect_target; the link stays open), and
 * RRC_ERR_IO, RRC_ERR_TIMEOUT or RRC_ERR_PROTOCOL when the link was lost or closed: the outcome is
 * unknown, so publish again with the same id (RRC_PUBLISH_CONFLICT means it was stored). When the
 * node ends the connection (RRC_SRV_NOT_ACCEPTING), the link is closed and every unanswered
 * publish is answered RRC_ERR_SERVER with that code. After a lost or closed link, the next send
 * opens it again. Returns RRC_ERR_ARG for a NULL conn or out, else RRC_OK.
 */
rrc_status_t rrc_publish_poll(rrc_conn_t *conn, uint32_t wait_ms, const rrc_publish_done_t **out);

/* Sent publishes whose answer rrc_publish_poll has not given yet. */
size_t rrc_publish_pending(const rrc_conn_t *conn);

#define RRC_ALTER_RETENTION 1u
#define RRC_ALTER_MAX_MESSAGE 2u
#define RRC_ALTER_SEGMENT 4u

/*
 * A change of topic settings: an expected version and at least one setting. Only the settings set
 * on the object change.
 */
typedef struct rrc_topic_change rrc_topic_change_t;

rrc_status_t rrc_topic_change_new(rrc_topic_change_t **out);

/* Safe with NULL. */
void rrc_topic_change_free(rrc_topic_change_t *change);

/* The settings version that the caller read with rrc_topic_list: at least 1. */
rrc_status_t rrc_topic_change_set_expected_version(rrc_topic_change_t *change, uint32_t version);

/* 0 keeps for ever. */
rrc_status_t rrc_topic_change_set_retention_ms(rrc_topic_change_t *change, uint64_t retention_ms);
rrc_status_t rrc_topic_change_set_max_message_bytes(rrc_topic_change_t *change, uint32_t bytes);
rrc_status_t rrc_topic_change_set_segment_bytes(rrc_topic_change_t *change, uint64_t bytes);

/*
 * What a change does, or did. changed has the fields whose value differs and reductions the changed
 * fields that take something away: a finite retention after for ever or a shorter one, a lower
 * largest message, a smaller segment size. When the retention is cut, detach_files, detach_bytes
 * and detach_messages are what the next retention pass removes, as seen by the leader now (a
 * snapshot). log_index is the entry of a change, 0 for a dry run or a change that alters nothing.
 */
typedef struct rrc_topic_alter_info {
	uint32_t topic_id;
	uint32_t settings_version; /* after the change, or the current one for a dry run */
	uint32_t changed;
	uint32_t reductions;
	uint64_t old_retention_ms;
	uint64_t new_retention_ms;
	uint32_t old_max_message_bytes;
	uint32_t new_max_message_bytes;
	uint64_t old_segment_bytes;
	uint64_t new_segment_bytes;
	uint32_t detach_files;
	uint64_t detach_bytes;
	uint64_t detach_messages;
	uint64_t log_index;
	int not_hosted; /* the node that answered does not run the group: detach_* are 0, not read */
} rrc_topic_alter_info_t;

/*
 * Change the settings of a topic, or with dry_run not 0 only read what the change would do. Needs
 * admin on the name. The request follows a redirect to the leader. A change that reduces something
 * fails with the server error CONFIRM_REQUIRED unless confirm_reduction is not 0. A settings
 * version that is not the current one fails with TOPIC_VERSION: read the topic again. A change
 * returns after the leader has applied it. Stored messages and files are never rewritten: a new
 * retention is read by the next retention pass and a new segment size at the next roll. RRC_ERR_ARG
 * when the change has no expected version or no setting.
 */
rrc_status_t rrc_topic_alter(rrc_conn_t *conn, const char *name, const rrc_topic_change_t *change,
                             int dry_run, int confirm_reduction,
                             const rrc_topic_alter_info_t **out);

/* A change of the enabled extensions of a topic: an expected version and at least one name. */
typedef struct rrc_topic_ext_change rrc_topic_ext_change_t;

rrc_status_t rrc_topic_ext_change_new(rrc_topic_ext_change_t **out);

/* Safe with NULL. */
void rrc_topic_ext_change_free(rrc_topic_ext_change_t *change);

/* The extension version of the topic: 1 when it was created, up by 1 with each change. */
rrc_status_t rrc_topic_ext_change_set_expected_version(rrc_topic_ext_change_t *change,
                                                       uint32_t version);

/*
 * Add a name to enable or to disable: 1 to RRC_EXT_NAME_MAX bytes, at most RRC_EXTS_MAX in each
 * list, no name twice in the two lists.
 */
rrc_status_t rrc_topic_ext_change_enable(rrc_topic_ext_change_t *change, const char *name);
rrc_status_t rrc_topic_ext_change_disable(rrc_topic_ext_change_t *change, const char *name);

/* Not 0: skip the check that every node has the extensions. */
rrc_status_t rrc_topic_ext_change_set_force(rrc_topic_ext_change_t *change, int force);

typedef struct rrc_topic_ext_info {
	uint32_t topic_id;
	uint32_t ext_version; /* after the change, or the current one for a dry run */
	uint32_t added;
	uint32_t removed;
	uint32_t enabled;   /* extensions enabled after the change */
	uint64_t log_index; /* 0 for a dry run or a change that alters nothing */
} rrc_topic_ext_info_t;

/*
 * Enable or disable extensions on a topic, or with dry_run not 0 only check the change. Needs admin
 * on the name. The request follows a redirect to the leader. An extension that a node has not
 * loaded fails with RRC_SRV_EXT_MISSING, and one that a node has not reported yet to a cluster
 * leader elected less than 3 seconds ago with RRC_SRV_BUSY: retry. A stale version fails with
 * RRC_SRV_TOPIC_VERSION. A change returns after the leader has applied it. RRC_ERR_ARG when the
 * change has no expected version or no name.
 */
rrc_status_t rrc_topic_ext(rrc_conn_t *conn, const char *name, const rrc_topic_ext_change_t *change,
                           int dry_run, const rrc_topic_ext_info_t **out);

/* States of rrc_health. */
#define RRC_HEALTH_OK 0
#define RRC_HEALTH_DEGRADED 1
#define RRC_HEALTH_UNHEALTHY 2

/* Reason bits of rrc_health. */
#define RRC_HEALTH_EXT_MISSING 1u   /* an enabled extension is not loaded */
#define RRC_HEALTH_APPLY_STOPPED 2u /* the apply is stopped for that extension */
/* A data group that lists the node is not open on it. rrc_group_list shows which group. */
#define RRC_HEALTH_GROUP_NOT_OPEN 4u
/*
 * The node lost its copy of the cluster group and answers every request but health with
 * RRC_SRV_NO_LEADER. Repair: drop the node, wipe it and add it again.
 */
#define RRC_HEALTH_CLUSTER_HELD_OUT 8u
/*
 * The log of a group on the node found the disk full. The node does not lead that group and takes
 * no writes for it until space is freed in txlog_dir; it then resumes without a restart.
 */
#define RRC_HEALTH_LOG_FULL 16u
/*
 * The index of a sealed partition file has waited 60 s or more to be written. Duplicate checks
 * stay right, but the ids wait in memory: look for disk errors in the node's log.
 */
#define RRC_HEALTH_INDEX_STALLED 32u
/*
 * A writer of the topic segments of a group on the node found the disk full in data_dir, or no
 * memory. The node does not lead that group and applies none of its entries until space or memory
 * is freed; it then resumes without a restart.
 */
#define RRC_HEALTH_SEGMENT_STALLED 64u

/*
 * The health of the node of this connection, leader or not: it is not redirected. Needs monitor
 * or admin on "*", except on a node with RRC_HEALTH_CLUSTER_HELD_OUT, which has no ACL table to
 * check and answers any client. A node whose Raft thread is stuck answers RRC_ERR_SERVER with
 * RRC_SRV_BUSY: treat that, and a failed request, as unhealthy. Either out pointer may be NULL.
 */
rrc_status_t rrc_health(rrc_conn_t *conn, int *state, uint32_t *reasons);

/* The state of a node that the answering node holds no recent report of. */
#define RRC_HEALTH_UNKNOWN 255

#define RRC_NODE_HOST_MAX 253u /* the DNS limit of a host name */
#define RRC_NODE_REPORT_NONE 0xFFFFFFFFu

/* Read through rrc_node_list_at or rrc_group_member: the host belongs to the list. */
typedef struct rrc_node {
	const char *host; /* "" when port is 0 */
	int32_t id;
	int voting;
	int leader;
	int self;      /* the node of this connection */
	int read_only; /* stays non-voting until a promote */
	int founded;   /* rrc_node_list self row only: the node applied the founding member list */
	/* rrc_group_list rows only: the member reported this group as not open on it. */
	int group_not_open;
	int state; /* RRC_HEALTH_OK, _DEGRADED, _UNHEALTHY or RRC_HEALTH_UNKNOWN */
	uint32_t reasons;
	uint32_t report_age_ms; /* RRC_NODE_REPORT_NONE when the node never reported */
	uint16_t port;
} rrc_node_t;

/* A list of nodes that the caller owns: rrc_node_list_free releases it. */
typedef struct rrc_node_list rrc_node_list_t;

/*
 * The members of the group and their health, as the node of this connection knows them. Any node
 * answers: the request is not redirected. Needs monitor or admin on "*". On success *out is a list
 * in the order of the node that answered, that the caller frees with rrc_node_list_free; it
 * outlives the next request and rrc_close. On failure *out is NULL.
 */
rrc_status_t rrc_node_list(rrc_conn_t *conn, rrc_node_list_t **out);

/* 0 for NULL. */
size_t rrc_node_list_count(const rrc_node_list_t *list);

/* Valid until the list is freed. NULL for a NULL list or i at or past the count. */
const rrc_node_t *rrc_node_list_at(const rrc_node_list_t *list, size_t i);

/* Safe with NULL. */
void rrc_node_list_free(rrc_node_list_t *list);

/* The names of the two groups that every cluster has. No topic is in the cluster group. */
#define RRC_GROUP_CLUSTER_NAME "cluster"
#define RRC_GROUP_DEFAULT_NAME "default"

/* Placement filters of a group: empty until a later release sets them. */
#define RRC_ZONE_MAX 64u
#define RRC_TAGS_MAX 8u
#define RRC_TAG_MAX 32u

/* Read through rrc_group_list_at: the strings and the members belong to the list. */
typedef struct rrc_group {
	const char *name;
	const char *leader_host; /* "" when unknown */
	const char *zone;        /* "" when not set */
	const char *const *tags; /* NULL when tag_count is 0 */
	size_t tag_count;
	size_t member_count; /* read each with rrc_group_member */
	/* On the node that answered, an upper bound: its log files times txlog_file_bytes. */
	uint64_t txlog_bytes;
	int32_t leader_id;    /* 0 when unknown */
	uint32_t topic_count; /* 0 for the cluster group */
	int is_cluster;       /* holds the membership and the topic table, and no topic */
	int is_default;
	/*
	 * A voter is unhealthy, has no recent report or reported this group as not open on it, or no
	 * leader is known. Without hosted: the node that answered is a voter of this group by the
	 * cluster's table and does not have it open.
	 */
	int degraded;
	/* The node that answered leads the group and moves the leader to another voter. */
	int transferring;
	/* The node that answered runs this group. When it does not, the members are not known. */
	int hosted;
	uint16_t leader_port; /* 0 when unknown */
} rrc_group_t;

/* A list of groups that the caller owns: rrc_group_list_free releases it. */
typedef struct rrc_group_list rrc_group_list_t;

/*
 * The groups of the cluster as the node of this connection knows them: the cluster group first,
 * then the default group, then the others in the order they were made. Any node answers: the
 * request is not redirected. Needs monitor or admin on "*". On success *out is a list of at least
 * 2 groups that the caller frees with rrc_group_list_free; it outlives the next request and
 * rrc_close. On failure *out is NULL. A list that changes length during the read is read again:
 * RRC_ERR_SERVER with RRC_SRV_BUSY when it keeps changing.
 */
rrc_status_t rrc_group_list(rrc_conn_t *conn, rrc_group_list_t **out);

/* 0 for NULL. */
size_t rrc_group_list_count(const rrc_group_list_t *list);

/* Valid until the list is freed. NULL for a NULL list or i at or past the count. */
const rrc_group_t *rrc_group_list_at(const rrc_group_list_t *list, size_t i);

/*
 * Member i of a group that rrc_group_list_at gave (any other pointer is undefined); its leader
 * field marks the leader of this group. NULL for a NULL group or i at or past member_count.
 */
const rrc_node_t *rrc_group_member(const rrc_group_t *group, size_t i);

/* Safe with NULL. */
void rrc_group_list_free(rrc_group_list_t *list);

/*
 * After rrc_leader_transfer, on the same connection: wait until the transfer is over, as the node
 * that started it sees it. RRC_OK when node_id leads, or when no transfer runs and *leader_id is
 * the leader (the transfer timed out, or another voter won). RRC_ERR_TIMEOUT after timeout_ms with
 * *leader_id the last leader seen, 0 when unknown. Needs monitor or admin on "*".
 */
rrc_status_t rrc_group_wait_leader(rrc_conn_t *conn, const char *group, int32_t node_id,
                                   uint32_t timeout_ms, int32_t *leader_id);

/*
 * Membership changes. Each needs admin on "*" and is redirected to the leader. RRC_OK means the
 * leader accepted the change, not that it is applied: read rrc_node_list to see the result.
 * Server errors: RRC_SRV_BUSY (a change is in progress: retry), RRC_SRV_MEMBER_EXISTS,
 * RRC_SRV_NOT_MEMBER, RRC_SRV_NOT_CAUGHT_UP, RRC_SRV_MEMBER_IS_LEADER, RRC_SRV_LIMIT,
 * RRC_SRV_MEMBER_ID_CONFLICT, RRC_SRV_MIN_VOTERS_FLOOR (drop-node only). drop-node gives
 * RRC_SRV_MEMBER_IS_LEADER while the node leads any group: rrc_leader_transfer moves it first.
 *
 * A node is named by its address, as written in its certificate and in the peer lines: the host
 * (up to RRC_NODE_HOST_MAX bytes, an IPv6 address without brackets) and the port (not 0). The
 * leader derives the node id from the address. Each call stores that id in *node_id when node_id is
 * not NULL.
 *
 * rrc_node_add adds a node. Without read_only the leader promotes it by itself when it has caught
 * up; with read_only it stays non-voting. rrc_node_promote makes a caught-up member a voter and
 * clears its read-only flag; a voter is a no-op. rrc_node_drop removes a member; it refuses the
 * leader and a change that leaves no voter.
 */
rrc_status_t rrc_node_add(rrc_conn_t *conn, const char *host, uint16_t port, int read_only,
                          int32_t *node_id);
rrc_status_t rrc_node_promote(rrc_conn_t *conn, const char *host, uint16_t port, int32_t *node_id);
rrc_status_t rrc_node_drop(rrc_conn_t *conn, const char *host, uint16_t port, int32_t *node_id);

typedef struct rrc_leader_transfer {
	int32_t node_id; /* the voter that takes over */
	uint64_t term;   /* the term of the leader that started the transfer */
} rrc_leader_transfer_t;

/*
 * Move the leader of a group (RRC_GROUP_CLUSTER_NAME included) to the voter at host:port, or with
 * host NULL and port 0 to the voter that the leader picks: an ok report and the most log, ties by
 * the lowest id. Needs admin on "*" and is redirected to the leader of the group. RRC_OK means the
 * transfer started: rrc_group_list shows the new leader, and the group has the transfer flag while
 * it runs. The group takes no publish during the transfer, at most one election timeout. A target
 * that already leads gives RRC_OK with its own id. Server errors:
 * RRC_SRV_NOT_FOUND (no such group), RRC_SRV_NO_LEADER (the group does not run on the node and no
 * report names its leader: retry), RRC_SRV_NOT_MEMBER, RRC_SRV_NOT_VOTER, RRC_SRV_NOT_CAUGHT_UP
 * (no report that lets it lead the group, or it lacks committed entries: a target must report ok,
 * or degraded only with RRC_HEALTH_GROUP_NOT_OPEN for another group), RRC_SRV_NO_CANDIDATE,
 * RRC_SRV_BUSY (a transfer runs: retry).
 */
rrc_status_t rrc_leader_transfer(rrc_conn_t *conn, const char *group, const char *host,
                                 uint16_t port, const rrc_leader_transfer_t **out);

/*
 * The settings that every node of a cluster shares. A cluster takes them at founding
 * (rrc_found_settings_t) and always holds a value for each. rrc_cluster_settings_defaults gives the
 * defaults of this library, the values a new rrc_found_settings_t holds; never NULL.
 * rrc_cluster_settings reads the values in use from the node that conn is connected to. min_voters
 * is the fewest voters that a node removal may leave. max_groups stops new groups only: a value
 * below the groups that exist removes none.
 */
#define RRC_MAX_FRAME_BYTES_MIN 65536u
#define RRC_MAX_FRAME_BYTES_MAX 8388608u
#define RRC_MAX_INFLIGHT_APPENDS_MIN 1u
#define RRC_MAX_INFLIGHT_APPENDS_MAX 1024u
#define RRC_MIN_VOTERS_MIN 2u
#define RRC_MIN_VOTERS_MAX 5u
#define RRC_MAX_GROUPS_MIN 1u
#define RRC_MAX_GROUPS_MAX 256u

typedef struct rrc_cluster_settings {
	uint64_t max_frame_bytes;      /* 64 KB to 8 MB */
	uint64_t max_inflight_appends; /* 1 to 1024 */
	uint64_t min_voters;           /* 2 to 5, at most the voters of the founding */
	uint64_t max_groups;           /* 1 to 256 data groups, the default one included */
} rrc_cluster_settings_t;

const rrc_cluster_settings_t *rrc_cluster_settings_defaults(void);
rrc_status_t rrc_cluster_settings(rrc_conn_t *conn, const rrc_cluster_settings_t **out);

/*
 * rrc_set_setting changes one cluster-wide setting in the log of the cluster. It needs admin on
 * "*" and is redirected to the leader. RRC_OK means the leader accepted the change: read
 * rrc_cluster_settings to see the saved value. A key that is unknown or a value out of its range
 * gives RRC_SRV_BAD_REQUEST. *restart is set to 1 when the value takes effect only after each node
 * restarts (max_frame_bytes), else 0; restart may be NULL.
 */
#define RRC_SETTING_MAX_FRAME_BYTES 1u
#define RRC_SETTING_MAX_INFLIGHT_APPENDS 2u
#define RRC_SETTING_MIN_VOTERS 3u
#define RRC_SETTING_MAX_GROUPS 4u

rrc_status_t rrc_set_setting(rrc_conn_t *conn, uint16_t key, uint64_t value, int *restart);

/*
 * Roll back a prepared transaction, named by its group and log index (both not 0). It needs admin
 * on "*" or the certificate that prepared the transaction. RRC_OK also when it was rolled back
 * before. Server errors: RRC_SRV_TXN_COMMITTED (nothing is changed), RRC_SRV_TXN_UNKNOWN,
 * RRC_SRV_DENIED, RRC_SRV_BUSY (not taken: call again).
 */
rrc_status_t rrc_txn_abort(rrc_conn_t *conn, uint32_t group, uint64_t index);

#define RRC_FOUND_NODES_MIN 3u
#define RRC_FOUND_NODES_MAX 16u

/* The most addresses that an rrc_node_addrs_t holds: the founding and the consumer limit. */
#define RRC_NODE_ADDRS_MAX 16u

/*
 * A list of node addresses, in the order added: the members of a founding, or the nodes a consumer
 * may reconnect to.
 */
typedef struct rrc_node_addrs rrc_node_addrs_t;

rrc_status_t rrc_node_addrs_new(rrc_node_addrs_t **out);

/* Safe with NULL. */
void rrc_node_addrs_free(rrc_node_addrs_t *addrs);

/*
 * Add a node, named by the address in its certificate (as in rrc_node_add): a host of 1 to
 * RRC_NODE_HOST_MAX bytes, an IPv6 address without brackets, and a port not 0. RRC_ERR_ARG for a
 * bad address, an address already in the list, or one above RRC_NODE_ADDRS_MAX.
 */
rrc_status_t rrc_node_addrs_add(rrc_node_addrs_t *addrs, const char *host, uint16_t port);

/*
 * The settings that a founding gives the cluster. A new object holds the defaults of this
 * library. Each setter takes a value in the range of its RRC_*_MIN and RRC_*_MAX constants, else
 * RRC_ERR_ARG.
 */
typedef struct rrc_found_settings rrc_found_settings_t;

rrc_status_t rrc_found_settings_new(rrc_found_settings_t **out);

/* Safe with NULL. */
void rrc_found_settings_free(rrc_found_settings_t *settings);

rrc_status_t rrc_found_settings_set_max_frame_bytes(rrc_found_settings_t *settings, uint64_t bytes);
rrc_status_t rrc_found_settings_set_max_inflight_appends(rrc_found_settings_t *settings,
                                                         uint64_t appends);

/* At most the voters of the founding: rrc_found_prepare checks it. */
rrc_status_t rrc_found_settings_set_min_voters(rrc_found_settings_t *settings, uint64_t voters);
rrc_status_t rrc_found_settings_set_max_groups(rrc_found_settings_t *settings, uint64_t groups);

/*
 * Founding of a cluster. The three calls go to a node that is forming (no saved member list): the
 * connection is to that node and is not redirected. Each needs admin on "*". Server errors:
 * RRC_SRV_NOT_FORMING, RRC_SRV_SELF_NOT_IN_LIST, RRC_SRV_FOUND_MISMATCH, RRC_SRV_DENIED.
 *
 * rrc_found_prepare asks the node to hold a member list of RRC_FOUND_NODES_MIN to
 * RRC_FOUND_NODES_MAX nodes and wait. The first voters nodes are voters (3 or 5, at most the
 * nodes), the rest are learners. settings is required: every node of the cluster saves these
 * values. RRC_ERR_ARG for a NULL settings or nodes, min_voters above voters, or a list that breaks
 * these rules. On success *digest is the value that
 * rrc_found_commit needs. rrc_found_commit makes the node save the held list and settings and start
 * as a member: its connection closes soon after the reply. rrc_found_abort drops a held list and
 * always succeeds on a forming node.
 */
rrc_status_t rrc_found_prepare(rrc_conn_t *conn, unsigned voters,
                               const rrc_found_settings_t *settings, const rrc_node_addrs_t *nodes,
                               uint32_t *digest);
rrc_status_t rrc_found_commit(rrc_conn_t *conn, uint32_t digest);
rrc_status_t rrc_found_abort(rrc_conn_t *conn);

/* What rrc_found_joiner did. */
typedef struct rrc_found_joiner {
	int prepared;     /* 1 when the new node has saved the member list, now or before */
	unsigned voters;  /* the voters of the cluster that the list was built from */
	int server_error; /* the RRC_SRV_* code when the new node refused, else RRC_SRV_NONE */
} rrc_found_joiner_t;

/*
 * The first step of adding a node that is forming (no saved member list): give it the member list
 * of the cluster and its settings, with itself as a learner, and tell it to save both and start as
 * a member.
 * cluster is a connection to a member, and base gives the files and options for the connection to
 * the new node (the node of base names the node of cluster). Needs admin on "*". When the cluster
 * already lists the address, the call asks that node for its node list and changes nothing: RRC_OK
 * when it is a member or answers RRC_SRV_FOUNDED, RRC_ERR_SERVER with server_error RRC_SRV_BUSY
 * when it answers RRC_SRV_FORMING (a removal of the address has not applied yet: call again
 * later), else the error of that connection or request.
 * RRC_ERR_ARG when the cluster has no 3 or 5 voters (see voters). Unlike other results, *out lives
 * in cluster and is set whatever the status once the arguments are valid and the member list was
 * read. After this, call rrc_node_add. A node that saved the list and was then not added keeps the
 * list: call this again. That works while the members, the voters and the settings of the cluster
 * are as the node saved them, else server_error is RRC_SRV_NOT_FORMING: wipe its data folder. A
 * node that was a member before, of this cluster or another, must always be wiped.
 */
rrc_status_t rrc_found_joiner(rrc_conn_t *cluster, const rrc_options_t *base, const char *host,
                              uint16_t port, const rrc_found_joiner_t **out);

/* What rrc_found_wait saw on the last pass. In each mask, bit i is the node added i-th. */
typedef struct rrc_found_wait {
	int leader_known;  /* a node reported a leader */
	int leader_view;   /* the leader itself answered: founded and the masks below come from it */
	int founded;       /* the leader applied the founding member list */
	uint32_t answered; /* a connection to the node and a node list succeeded */
	uint32_t listed;   /* the leader lists the node */
	uint32_t reported; /* the leader holds a health report of the node */
} rrc_found_wait_t;

/*
 * Wait for a founding to finish. base gives the files and the options of the connection (its node
 * is ignored and may be unset). Each pass connects to every named node and reads its node list, and
 * it repeats about every 500 ms until wait_ms passes. A connect in a pass takes at most 2 s. RRC_OK
 * when the leader applied the founding member list, lists every named node and holds a health
 * report of each. Until the list is applied the leader answers MEMBER_ADD with RRC_SRV_BUSY.
 * RRC_ERR_TIMEOUT when wait_ms passed first: *out shows what was missing. RRC_ERR_ARG for a bad
 * list. On RRC_OK and RRC_ERR_TIMEOUT *out is a result that rrc_found_wait_free releases, else
 * NULL.
 */
rrc_status_t rrc_found_wait(const rrc_options_t *base, const rrc_node_addrs_t *nodes,
                            uint32_t wait_ms, rrc_found_wait_t **out);

/* Safe with NULL. */
void rrc_found_wait_free(rrc_found_wait_t *wait);

/*
 * One message of a topic, from rrc_sample. The key, the value and the headers belong to the
 * sample until rrc_sample_free. The struct grows only at the end.
 */
typedef struct rrc_sample {
	uint64_t sequence;
	uint64_t commit_time_us;
	uint8_t message_id[RRC_ID_BYTES];
	const uint8_t *key; /* NULL when key_len is 0 */
	size_t key_len;
	const uint8_t *value; /* NULL when value_len is 0, and when the value is omitted */
	size_t value_len;
	size_t value_size;    /* the real size of the value, also when it is omitted */
	size_t header_count;  /* read them with rrc_sample_header, also when the value is omitted */
	uint32_t payload_tag; /* 0 for no tag */
	int value_omitted;    /* not 0: the message is above the budget, so the value is not sent */
} rrc_sample_t;

/*
 * Read one committed message of a topic, to preview it. Which message is up to the server. It
 * changes no state: it has no cursor and no ack. Needs consume on the topic (admin is not enough).
 * budget is the most bytes of key, headers and value that the reply may hold, 0 for the server
 * default: a message above it comes back with value_omitted. On RRC_OK *out is the sample, which
 * the caller owns and releases with rrc_sample_free, or NULL when the topic holds no message. The
 * sample stays valid after the next request and after rrc_close. On any failure *out is NULL.
 * RRC_ERR_ARG for a NULL argument. RRC_ERR_SERVER with RRC_SRV_LIMIT when the key and headers
 * alone are above the budget.
 */
rrc_status_t rrc_sample(rrc_conn_t *conn, const char *topic, uint32_t budget, rrc_sample_t **out);

/*
 * Read header number index of a sampled message, from 0 in the order of the publish. Names that
 * start with RRC_HEADER_BROKER_PREFIX are the broker's. The views live until rrc_sample_free.
 * sample must come from rrc_sample. RRC_ERR_ARG for a NULL argument or an index at or above
 * header_count.
 */
rrc_status_t rrc_sample_header(const rrc_sample_t *sample, size_t index, rrc_header_t *out);

/* Safe with NULL. */
void rrc_sample_free(rrc_sample_t *sample);

#define RRC_EXT_OP_MAX 31u
#define RRC_EXT_TEXT_MAX 256u
#define RRC_EXT_BODY_MAX (1024u * 1024u)

/* The answer of the handler. code is 0 for success, else the code of the handler. */
typedef struct rrc_ext_result {
	uint32_t code;
	const char *text; /* "" when code is 0 */
} rrc_ext_result_t;

/*
 * Call an op of an extension. topic is NULL or "" for a global op, else the topic name. The right
 * that the op needs is checked on the topic, or on "*" for a global op. The request follows a
 * redirect to the leader. A handler that fails gives RRC_OK with a result code not 0: only the
 * server refusing the call (no such extension or op, not enabled on the topic, denied) gives
 * RRC_ERR_SERVER. body may be NULL when len is 0, and len is at most RRC_EXT_BODY_MAX. reply and
 * result may be NULL; result is given by pointer. On success *reply is the reply of the handler
 * that rrc_ext_free releases (NULL when *reply_len is 0).
 */
rrc_status_t rrc_ext_call(rrc_conn_t *conn, const char *ext, const char *op, const char *topic,
                          const void *body, size_t len, uint8_t **reply, size_t *reply_len,
                          const rrc_ext_result_t **result);

/* Safe with NULL. */
void rrc_ext_free(uint8_t *reply);

/*
 * The verdict of the last RRC_ERR_REJECTED on a connection. ext is at most RRC_EXT_NAME_MAX bytes
 * and text fewer than RRC_EXT_TEXT_MAX; both are "" when code is 0.
 */
typedef struct rrc_rejection {
	const char *ext;
	const char *text;
	uint32_t code; /* the code of the extension, at least 1; 0 when there is no rejection */
} rrc_rejection_t;

/*
 * The last rejection on this connection, owned by it. code is 0 unless the last request was
 * rejected. The struct and its strings stay valid until rrc_close; the next request or rejected
 * publish answer changes them.
 */
const rrc_rejection_t *rrc_last_rejection(const rrc_conn_t *conn);

/*
 * The node named by the last REDIRECT this connection got, whether a request followed it or not
 * (with max_redirects 0 or from rrc_publish_poll). *host stays valid until the next request, poll
 * or rrc_close. RRC_ERR_ARG for a NULL argument or when there is none.
 */
rrc_status_t rrc_redirect_target(const rrc_conn_t *conn, const char **host, uint16_t *port);

/* rrc_redirect_group with no REDIRECT yet, or a NULL connection. */
#define RRC_GROUP_NONE UINT32_MAX

/*
 * The group of the last REDIRECT: 0 the cluster group, else a data group. A request for a topic
 * that does not exist, or without a right on it, names the default group.
 */
uint32_t rrc_redirect_group(const rrc_conn_t *conn);

/* The term of the group leader that the last REDIRECT knew, 0 with none. A higher one is newer. */
uint64_t rrc_redirect_term(const rrc_conn_t *conn);

/*
 * 1 when the target of the last REDIRECT leads its group: requests of that group go there. 0 when
 * it is another member that serves the request (a consumer or a sample), or with none.
 */
int rrc_redirect_leads(const rrc_conn_t *conn);

/*
 * Read the ACL rules. A caller without admin on "*" reads the rules whose principal pattern
 * matches its own principal, and the rules whose topic pattern is covered by a topic pattern it
 * has admin on (a pattern ending in '*' covers every pattern that starts with it without the '*',
 * any other only itself). Only rules of the table give that admin, never admin_principal. Each
 * rule comes once, in table order. principal is NULL for every rule, else only the rules
 * whose principal pattern equals it. On success *out is a list, possibly empty, that the caller
 * frees with rrc_acl_list_free (it outlives the next request and rrc_close), and *version, when
 * version is not NULL, is the version of the table that the whole list comes from. On failure *out
 * is NULL. A table that changes during the read is read again: RRC_ERR_SERVER with
 * RRC_SRV_ACL_VERSION when it keeps changing.
 */
rrc_status_t rrc_acl_list(rrc_conn_t *conn, const char *principal, rrc_acl_list_t **out,
                          uint64_t *version);

/* 0 for NULL. */
size_t rrc_acl_list_count(const rrc_acl_list_t *list);

/* Valid until the list is freed. NULL for a NULL list or i at or past the count. */
const rrc_acl_rule_t *rrc_acl_list_at(const rrc_acl_list_t *list, size_t i);

/* Safe with NULL. */
void rrc_acl_list_free(rrc_acl_list_t *list);

/*
 * Change the ACL rules with a batch of 1 to RRC_ACL_BATCH_MAX rows (RRC_ERR_ARG for NULL or none).
 * The rows apply in order and all or none take effect. expected_version is the version from
 * rrc_acl_list: the server refuses with RRC_SRV_ACL_VERSION when the table has changed since. A
 * missing rule in a REMOVE row fails the batch with RRC_SRV_NOT_FOUND. With admin on "*" any rule
 * may change. Without it, every row needs a topic pattern covered by a topic pattern the caller has
 * admin on (as rrc_acl_list explains), and a REMOVE_PRINCIPAL row needs every rule of that
 * principal covered: else RRC_SRV_DENIED for the whole batch. Such a caller cannot grant monitor
 * (RRC_SRV_BAD_REQUEST). Each node applies the change a moment apart: right after a grant, a
 * publish can still be RRC_SRV_DENIED.
 */
rrc_status_t rrc_acl_change(rrc_conn_t *conn, uint64_t expected_version,
                            const rrc_acl_batch_t *batch, const rrc_acl_changed_t **out);

/*
 * A consumer: one named subscription to a topic on a connection of its own. Messages come in
 * batches, in topic sequence order. The server remembers per subscription name how far the
 * messages were acknowledged, and a consumer that opens the name again starts after that point.
 * The server sends at most its delivery window ([consume] window_messages) of messages that are
 * not acknowledged, so a consumer that never acknowledges stops getting batches.
 */
typedef struct rrc_consumer rrc_consumer_t;

#define RRC_SUB_NAME_MAX 127u
#define RRC_BATCH_MESSAGES_MAX 4096u

/*
 * Where a name with no usable place starts: one never acknowledged, or one whose next message
 * retention deleted. A name with a usable place opens there whatever the start.
 */
#define RRC_START_RESUME 0u   /* at the first message kept; a place past retention is refused */
#define RRC_START_EARLIEST 1u /* at the first message kept: the deleted ones are skipped */
#define RRC_START_LATEST 2u   /* after the last message: only new ones come */

#define RRC_CONSUMER_NODES_MAX 16u /* more nodes to dial: as many as the largest group */

/*
 * The client keepalive of rrc_consumer_next. The minimum is our choice, so that tests run fast; the
 * server's own minimum is 1,000. The maximum is the server's.
 */
#define RRC_CONSUMER_KEEPALIVE_MIN_MS 100u
#define RRC_CONSUMER_KEEPALIVE_MAX_MS 3600000u

/*
 * The options of rrc_consumer_open, an opaque object. A new object holds the defaults. Each setter
 * returns RRC_ERR_ARG for a NULL object or a bad value and keeps the old value then. An open reads
 * the object and never changes it: one object may serve many opens, on several threads, while no
 * thread sets it.
 */
typedef struct rrc_consumer_options rrc_consumer_options_t;

/* RRC_ERR_ARG for a NULL out, RRC_ERR_NOMEM. Release with rrc_consumer_options_free. */
rrc_status_t rrc_consumer_options_new(rrc_consumer_options_t **out);

/* Safe with NULL. */
void rrc_consumer_options_free(rrc_consumer_options_t *copts);

/* Messages per batch: 0 (the default) for the server's, else at most RRC_BATCH_MESSAGES_MAX. */
rrc_status_t rrc_consumer_options_set_batch_max_messages(rrc_consumer_options_t *copts,
                                                         uint32_t messages);

/* Bytes per batch: 0 (the default) for the server's; the server cuts it to its maximum. */
rrc_status_t rrc_consumer_options_set_batch_max_bytes(rrc_consumer_options_t *copts,
                                                      uint32_t bytes);

/* RRC_START_RESUME (the default), RRC_START_EARLIEST or RRC_START_LATEST; a reconnect resumes. */
rrc_status_t rrc_consumer_options_set_start(rrc_consumer_options_t *copts, uint32_t start);

/* 0 (the default) is 30,000; else RRC_CONSUMER_KEEPALIVE_MIN_MS to _MAX_MS. */
rrc_status_t rrc_consumer_options_set_keepalive_ms(rrc_consumer_options_t *copts,
                                                   uint32_t keepalive_ms);

/*
 * More nodes for a reconnect, in their order. The list is copied, so the caller may free it at
 * once; NULL clears it. RRC_ERR_NOMEM when the copy fails.
 */
rrc_status_t rrc_consumer_options_set_nodes(rrc_consumer_options_t *copts,
                                            const rrc_node_addrs_t *nodes);

/*
 * One consumed message, read by pointer from rrc_batch_message. It belongs to the consumer, with
 * its key, value and headers. The struct grows only at the end.
 */
typedef struct rrc_message {
	uint64_t sequence; /* the place of the message in the topic, from 1 */
	uint64_t commit_time_us;
	uint8_t message_id[RRC_ID_BYTES];
	const uint8_t *key; /* NULL when key_len is 0 */
	size_t key_len;
	const uint8_t *value; /* NULL when value_len is 0 */
	size_t value_len;
	size_t header_count;  /* read them with rrc_message_header */
	uint32_t payload_tag; /* 0 for no tag */
	int redelivered;      /* this node sent the message before: it may have been processed */
	int txn_first;        /* the first message of its transaction */
	int txn_last;         /* the last message of its transaction */
} rrc_message_t;

/*
 * Read header number index of a consumed message, from 0 in the order of the publish. Names that
 * start with RRC_HEADER_BROKER_PREFIX are the broker's. The views live as long as the key and
 * value. message must come from rrc_batch_message. RRC_ERR_ARG for a NULL argument or an index at
 * or above header_count.
 */
rrc_status_t rrc_message_header(const rrc_message_t *message, size_t index, rrc_header_t *out);

/*
 * A batch of consumed messages, read by pointer from rrc_consumer_next. It belongs to the
 * consumer. The struct grows only at the end.
 */
typedef struct rrc_batch {
	size_t count;            /* the messages, in sequence order; read them with rrc_batch_message */
	uint64_t first_sequence; /* 0 when count is 0 */
	uint64_t last_sequence;
} rrc_batch_t;

/* Message i of a batch from rrc_consumer_next, from 0. NULL for a NULL batch or i >= count. */
const rrc_message_t *rrc_batch_message(const rrc_batch_t *batch, size_t i);

/*
 * Connect and subscribe to a topic under a subscription name (1 to RRC_SUB_NAME_MAX bytes). Needs
 * consume on the topic. The request follows a redirect to the node that serves the consumer, so
 * the server_id of opts is a prefix when more than one node can answer. copts may be NULL for the
 * defaults. A second consumer of one name stands by and gets no messages until the first is gone.
 * The first is gone when it closes: the standby goes on right after its last acknowledgment. It is
 * also gone when its node hears nothing from the group leader for [consume] owner_timeout: the
 * standby may get again what was acknowledged within the last [consume] ack_flush_interval, and
 * the first gets no more messages. A new group leader needs nothing from the caller.
 * The start of copts applies only when no consumer of the name is open: a standby keeps the place.
 * RRC_ERR_ARG: opts NULL or with no node or no TLS files, a NULL out, a NULL or empty name, or a
 * name that is too long. RRC_ERR_SERVER: the server refused,
 * and *server_error (may be NULL) is the RRC_SRV_* code, for example RRC_SRV_DENIED,
 * RRC_SRV_UNKNOWN_TOPIC, RRC_SRV_CURSOR_BEHIND_RETENTION (with RRC_START_RESUME: open again with
 * RRC_START_EARLIEST or RRC_START_LATEST to skip the deleted messages), RRC_SRV_BUSY (try again
 * later), RRC_SRV_NO_LEADER (try again later), RRC_SRV_STOPPING (the node refused the hello or
 * the subscribe: open again later or elsewhere). A refusal closes the connection: open again to
 * retry. Release with rrc_consumer_close. RRC_ERR_ARG also for max_redirects 0 in opts: the server
 * picks the node that serves a consumer.
 */
rrc_status_t rrc_consumer_open(const rrc_options_t *opts, const char *topic, const char *name,
                               const rrc_consumer_options_t *copts, rrc_consumer_t **out,
                               int *server_error);

/*
 * Safe with NULL. The server keeps the subscription name and its place. Closes the connection as
 * rrc_close does, so an acknowledgment sent just before reaches the server.
 */
void rrc_consumer_close(rrc_consumer_t *consumer);

/*
 * Wait up to timeout_ms for the next batch. 0 does not wait. On RRC_OK *out points at the batch,
 * with count 0 when none came: the topic has no new message, another consumer of the name is the
 * active one, or the delivery window is full. On any failure *out is NULL; RRC_ERR_ARG for a NULL
 * out. The batch and its messages, keys, values and headers belong to the consumer and stay valid
 * until the next call of rrc_consumer_next, rrc_consumer_seek or rrc_consumer_close on it.
 * RRC_ERR_ENDED: the server ended the subscription for good (RRC_SRV_TOPIC_DELETED,
 * RRC_SRV_UNKNOWN_TOPIC, RRC_SRV_DENIED, RRC_SRV_CURSOR_BEHIND_RETENTION or RRC_SRV_BAD_REQUEST in
 * rrc_consumer_server_error); every later call returns it too.
 *
 * Reconnect: a call on a closed connection first dials one round, once each in this order: the node
 * that served last (left out when it sent RRC_SRV_STOPPING), the node of opts, then the nodes of
 * copts; an address is tried once. A round after a failed one starts at the address after the last
 * one tried and goes around, so that calls with a short timeout_ms, or behind a node that hangs,
 * still reach every address in turn; a round after a connection that worked starts at its node.
 * Each try follows redirects and subscribes with RRC_START_RESUME, whatever the start of copts was,
 * so messages that were not acknowledged come again. The first try always runs; no later one
 * starts after timeout_ms, and each is bounded by the timeout of opts. The round never sleeps.
 * When every try fails the call returns the last one's failure at once, for example
 * RRC_ERR_SERVER with RRC_SRV_BUSY (see rrc_not_taken): the caller waits and calls again. A
 * refusal for good ends the consumer with RRC_ERR_ENDED. A connection that drops during the call
 * (a failed read, a pushed error such as RRC_SRV_STOPPING, a dead keepalive) closes and starts the
 * round in the same call when time is left, at most one round per call; else the next call dials.
 * RRC_ERR_PROTOCOL closes the connection without a round in that call.
 *
 * Keepalive: after keepalive_ms with no frame from the server the call sends a PING, at most one
 * per keepalive_ms; after 3 x keepalive_ms with none the connection is dead: RRC_ERR_TIMEOUT, or a
 * reconnect when time is left. Only this call watches the link: see rrc_consumer_ping.
 */
rrc_status_t rrc_consumer_next(rrc_consumer_t *consumer, uint32_t timeout_ms,
                               const rrc_batch_t **out);

/*
 * Acknowledge every message up to sequence: acknowledging is cumulative, so it covers all earlier
 * messages too. Acknowledge a batch with its last_sequence; the batch need not be valid any more.
 * RRC_OK means the acknowledgment was sent, not that the server stored it: after a failure of the
 * server or the connection, messages can come again. RRC_OK without sending anything for a
 * sequence that the consumer did not get since its last connection, seek or move by the server
 * (its message comes again): once it came again, it is acknowledged. So after a seek back to
 * process messages again, acknowledge only sequences of batches from after the seek. RRC_ERR_ARG:
 * a NULL consumer, sequence 0, or a sequence above every one the consumer got. RRC_ERR_ENDED as
 * for rrc_consumer_next. A failed write closes the connection of the consumer. On a closed
 * connection it returns RRC_ERR_IO and does not dial: the next rrc_consumer_next reconnects, and
 * the messages come again.
 */
rrc_status_t rrc_consumer_ack(rrc_consumer_t *consumer, uint64_t sequence);

#define RRC_SEEK_SEQUENCE 0u /* value is the sequence of the next message, at most the last + 1 */
#define RRC_SEEK_EARLIEST 1u /* the first message that the topic still has; value is 0 */
#define RRC_SEEK_LATEST 2u   /* after the last message: only new ones come; value is 0 */
#define RRC_SEEK_TIME 3u     /* the first message committed at or after value, in microseconds */

/*
 * Move the consumer to another place in the topic. On RRC_OK the server stored the new place for
 * the subscription name, *cursor (may be NULL) is the sequence the consumer stands after, and
 * rrc_consumer_next delivers from the first message after it. RRC_SEEK_TIME with no message at or
 * after the time is RRC_SEEK_LATEST. Batches that arrive before the reply are not delivered: after
 * RRC_OK the server sends from the new place, and a batch from before the seek is no longer
 * acknowledged (rrc_consumer_ack returns RRC_OK and sends nothing until it comes again).
 * RRC_ERR_ARG: an unknown kind, or a value with RRC_SEEK_EARLIEST or RRC_SEEK_LATEST; nothing is
 * sent. RRC_ERR_SERVER: the server refused, with the code in rrc_consumer_server_error:
 * RRC_SRV_BAD_REQUEST (a sequence of 0 or past the end), RRC_SRV_STANDBY (this consumer is not the
 * active one: another consumer of the name is, or the server has not made this one active yet,
 * which right after the open is normal; seek again later), RRC_SRV_CURSOR_BEHIND_RETENTION (the
 * sequence is no longer kept), RRC_SRV_BUSY (it is not known whether the place moved: the same seek
 * is safe to repeat, as it sets an absolute place; this is the one BUSY that may follow a request
 * that was taken), RRC_SRV_NO_LEADER (not taken: seek again later), RRC_SRV_DENIED. A refusal keeps
 * the subscription and the connection, so the seek can be made again. But when batches arrived
 * before the refusal they are lost to this connection: the next rrc_consumer_next then closes it
 * and reconnects, and they come again, unless a seek succeeded first.
 * RRC_ERR_TIMEOUT: no reply in timeout_ms; it is not known whether the place moved. That and any
 * other failure close the connection. On a closed connection the seek returns RRC_ERR_IO and does
 * not dial: rrc_consumer_next reconnects. RRC_ERR_ENDED as there.
 */
rrc_status_t rrc_consumer_seek(rrc_consumer_t *consumer, uint8_t kind, uint64_t value,
                               uint64_t *cursor);

/*
 * Write one PING, to keep the connection while the caller works on a batch for longer than the
 * server's keepalive ([server] client_keepalive_ms, 3 x of it is the cut). It never reads: the
 * PONG is skipped by the next rrc_consumer_next. It does not help against the server's send stall
 * ([server] client_send_stall_ms): while frames wait to go out, a client that reads nothing for
 * that long is cut. RRC_OK: written. RRC_ERR_IO on a closed connection, which it does not dial.
 * RRC_ERR_ENDED as for rrc_consumer_next. A failed write closes the connection.
 */
rrc_status_t rrc_consumer_ping(rrc_consumer_t *consumer);

/* How many times rrc_consumer_next reconnected the consumer. */
int rrc_consumer_reconnects(const rrc_consumer_t *consumer);

/* The code of the last RRC_ERR_SERVER or RRC_ERR_ENDED on this consumer, else RRC_SRV_NONE. */
int rrc_consumer_server_error(const rrc_consumer_t *consumer);

/* The node of the last connection: the one it followed a redirect to, if any. */
const char *rrc_consumer_peer_host(const rrc_consumer_t *consumer);
uint16_t rrc_consumer_peer_port(const rrc_consumer_t *consumer);

#ifdef __cplusplus
}
#endif

#endif
