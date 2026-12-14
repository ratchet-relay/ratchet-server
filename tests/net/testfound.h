/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RRT_TESTFOUND_H
#define RRT_TESTFOUND_H

#include <stdint.h>

/*
 * Founding and joining through the client library, for tests that start nodes in the forming
 * state. A call blocks until the nodes answer, so a test that ticks its servers by hand starts the
 * work with the _start calls, ticks, and polls. Every call uses the client certificate cert, key
 * and the CA ca, which need admin on "*" on the nodes.
 */
typedef struct rrt_found rrt_found_t;

/* Prepare and commit one list of count nodes (127.0.0.1 and ports) on every node. 0 on success. */
int rrt_found_start(const char *cert, const char *key, const char *ca, const uint16_t *ports,
                    int count, unsigned voters, rrt_found_t **out);

/* rrt_found_start that commits the last node late_ms after the others, as a slow link does. */
int rrt_found_start_late(const char *cert, const char *key, const char *ca, const uint16_t *ports,
                         int count, unsigned voters, uint32_t late_ms, rrt_found_t **out);

/* Give the forming node at join_port the member list of the cluster that cluster_port serves. */
int rrt_join_start(const char *cert, const char *key, const char *ca, uint16_t cluster_port,
                   uint16_t join_port, rrt_found_t **out);

/* rrc_node_add of the node at add_port through the node at cluster_port (not read-only). */
int rrt_add_start(const char *cert, const char *key, const char *ca, uint16_t cluster_port,
                  uint16_t add_port, rrt_found_t **out);

/* rrc_found_wait on count nodes (127.0.0.1 and ports) for at most wait_ms. */
int rrt_found_wait_start(const char *cert, const char *key, const char *ca, const uint16_t *ports,
                         int count, uint32_t wait_ms, rrt_found_t **out);

/* After a found wait ended: its status and whether the leader answered and was founded. */
void rrt_found_wait_result(const rrt_found_t *f, int *status, int *leader_view, int *founded);

/* 1 when the work ended: *rc is 0 when it went through. 0 while it runs. */
int rrt_found_poll(rrt_found_t *f, int *rc);

/* After a join or an add ended: the status of the call and the RRC_SRV_* error it saw. */
void rrt_join_result(const rrt_found_t *f, int *status, int *server_error);

/* Waits for the work if it still runs, then frees it. */
void rrt_found_free(rrt_found_t *f);

/* Start and wait. For servers that run their own threads. */
int rrt_found_run(const char *cert, const char *key, const char *ca, const uint16_t *ports,
                  int count, unsigned voters);

#endif
