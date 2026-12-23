/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RRT_TESTCLUSTER_H
#define RRT_TESTCLUSTER_H

#include <stdint.h>

#include "ratchet/client/rr_client.h"
#include "ratchet/server/server.h"
#include "testpki.h"

/*
 * Three servers on loopback with real disks and mTLS, for tests of the client library and the
 * tools. Certificates in root: ca.crt, admin.crt, user.crt and their keys. The admin is [security]
 * admin_principal.
 */
#define TC_NODES 3
#define TC_NODE_PREFIX "spiffe://rr.test/node/"
#define TC_ADMIN "spiffe://rr.test/admin"
#define TC_USER "spiffe://rr.test/user"

/* Slot TC_NODES is the joiner of tc_start_joiner. tc_start_forming uses up to TC_SLOTS slots. */
#define TC_SLOTS 6
extern uint16_t tc_ports[TC_SLOTS];
extern rr_server_t *tc_srv[TC_SLOTS];

/* Remove the old files under root and make the certificates. Returns 0 on success. */
int tc_setup(const char *root);

/*
 * The [consume] window_messages of the servers that start after this call. 0 is the default of
 * the server again.
 */
void tc_set_window(uint32_t messages);

/*
 * The [server] client_keepalive_ms of the servers that start after this call. 0 is the default of
 * the server again.
 */
void tc_set_client_keepalive(uint32_t ms);

/* The checkpoint_interval of the servers that start after this call. 0 is 50 ms again. */
void tc_set_checkpoint_interval(uint32_t ms);

/* Start the servers on free ports. Returns 0 on success. */
int tc_start(void);

/*
 * Start nodes clustered servers (1 to TC_SLOTS) with no saved list, no peer and no bootstrap: they
 * wait in the forming state. A node that is founded is destroyed and created again by its thread.
 * Returns 0 on success.
 */
int tc_start_forming(int nodes);

/*
 * Start a fourth server, node 4, with no bootstrap and the three nodes as seeds. It waits to be
 * added. tc_stop stops it. Returns 0 on success.
 */
int tc_start_joiner(void);

/*
 * Wait until the joiner, given its member list by add-node, has restarted as a member, within
 * about 30 s: the restart closes its client connections and refuses new ones. 0 on success.
 */
int tc_wait_joiner_member(void);

/* Stop the joiner, wipe its data and start it again on the same port, forming. 0 on success. */
int tc_restart_joiner(void);

/* Start the joiner again, after tc_stop_node or tc_crash_node, with its data. 0 on success. */
int tc_resume_joiner(void);

/* Delete the cluster group copy of the stopped joiner and its held mark. 0 on success. */
int tc_lose_joiner_cluster_copy(void);

/* Stop the three nodes, wipe them and found a new cluster on the same ports. 0 on success. */
int tc_found_again(void);

void tc_stop(void);

/* Stop and destroy one node. The others keep running. */
void tc_stop_node(int i);

#ifdef RR_TEST_HOOKS
/* The same without the final checkpoint, as after a crash. */
void tc_crash_node(int i);
#endif

/* The index of the data group leader, or -1. */
int tc_leader(void);

/* The index of the cluster group leader, or -1. */
int tc_cluster_leader(void);

/* Whether this node leads the group (0 = cluster). A node that is cut off can still say so. */
int tc_leads(int node, uint32_t group_id);

/* Reads of server state from the test thread, serialized with the node ticks. */
rr_status_t tc_topic_find(int node, const char *name, uint32_t *topic_id);
uint64_t tc_acl_version(int node);
int tc_authorize(int node, const char *principal, const char *topic, uint8_t action);

/* Wait until every started node applied the rule that allows this. Returns 0 on success. */
int tc_wait_allowed(const char *principal, const char *topic, uint8_t action);

/* The node name in the certificate of node i (0 based): the --server-id of a client that checks it.
 */
void tc_node_uri(int i, char *out, size_t cap);

/* A certificate path of root for a principal name: admin or user. */
void tc_cert_path(const char *who, char *out, size_t cap);
void tc_key_path(const char *who, char *out, size_t cap);
void tc_ca_path(char *out, size_t cap);

/* The settings of a new topic, set field by field as the tests do; 0 keeps a default. */
typedef struct tc_topic {
	uint32_t partitions;
	uint64_t max_message_bytes;
	uint64_t segment_bytes;
	uint64_t retention_ms;
	uint8_t encryption;
	const char *const *extensions;
	size_t extension_count;
	int force;
	const char *group;
	int create_group;
} tc_topic_t;

/* rrc_topic_create with t (may be NULL) as an options object; a refused setting gives its status.
 */
rrc_status_t tc_topic_create(rrc_conn_t *c, const char *name, const tc_topic_t *t,
                             const rrc_topic_created_t **out);

/* The rule of an ACL change row, with its own strings. */
typedef struct tc_acl_rule {
	char principal[RRC_ACL_PRINCIPAL_MAX + 1];
	char topic[RRC_ACL_TOPIC_MAX + 1];
	uint8_t actions; /* RRC_ACL_* bits */
} tc_acl_rule_t;

/* A row of an ACL change, set field by field as the tests do. */
typedef struct tc_acl_row {
	uint8_t op; /* RRC_ACL_ADD, RRC_ACL_REMOVE or RRC_ACL_REMOVE_PRINCIPAL */
	tc_acl_rule_t rule;
} tc_acl_row_t;

/* rrc_acl_change with the rows put into a batch; a row the batch refuses gives its status. */
rrc_status_t tc_acl_change(rrc_conn_t *c, uint64_t version, const tc_acl_row_t *rows, size_t count,
                           const rrc_acl_changed_t **out);

#endif
