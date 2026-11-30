#ifndef RRT_TESTCLUSTER_H
#define RRT_TESTCLUSTER_H

#include <stdint.h>

#include "ratchet/server/server.h"
#include "testpki.h"

/*
 * Three servers on loopback with real disks and mTLS, for tests of the client library and the
 * tools. Certificates in root: ca.crt, admin.crt, user.crt and their keys. The admin is [bootstrap]
 * admin_principal.
 */
#define TC_NODES 3
#define TC_NODE_PREFIX "spiffe://rr.test/node/"
#define TC_ADMIN "spiffe://rr.test/admin"
#define TC_USER "spiffe://rr.test/user"

extern uint16_t tc_ports[TC_NODES];
extern rr_server_t *tc_srv[TC_NODES];

/* Remove the old files under root and make the certificates. Returns 0 on success. */
int tc_setup(const char *root);

/* Start the servers on free ports. Returns 0 on success. */
int tc_start(void);

void tc_stop(void);

/* The index of the leader, or -1. */
int tc_leader(void);

/* Reads of server state from the test thread, serialized with the node ticks. */
rr_status_t tc_topic_find(int node, const char *name, uint32_t *topic_id);
uint64_t tc_acl_version(int node);
int tc_authorize(int node, const char *principal, const char *topic, uint8_t action);

uint16_t tc_free_port(void);

/* A certificate path of root for a principal name: admin or user. */
void tc_cert_path(const char *who, char *out, size_t cap);
void tc_key_path(const char *who, char *out, size_t cap);
void tc_ca_path(char *out, size_t cap);

#endif
