/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_TXN_LEASE_H
#define RR_TXN_LEASE_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/core/topic_name.h"

/*
 * The replicated leases of one group: the active role of a subscription (topic id and name). A row
 * names the node and the connection (session) that hold it. A subscription with no row has no
 * owner. The apply step owns the table and the Raft thread reads it. Not thread safe. Rows are
 * sorted by topic id and name.
 */
typedef struct rr_lease_table rr_lease_table_t;

/* The most rows. A guess until the benchmark. */
#define RR_LEASE_ROWS_MAX 65536u

typedef struct rr_lease {
	uint32_t topic_id;
	uint32_t owner_node;
	uint64_t owner_session;
	char name[RR_TOPIC_NAME_MAX];
} rr_lease_t;

rr_status_t rr_lease_table_create(rr_lease_table_t **out);
void rr_lease_table_destroy(rr_lease_table_t *t);

/* Replace the table with a saved one. RR_ERR_CORRUPT for rows out of order or a bad row. */
rr_status_t rr_lease_table_load(rr_lease_table_t *t, const rr_lease_t *rows, size_t count);

size_t rr_lease_table_count(const rr_lease_table_t *t);

/* NULL when i is out of range. Valid until the next change. */
const rr_lease_t *rr_lease_table_row(const rr_lease_table_t *t, size_t i);

/* The rows in order, or NULL for an empty table. For the checkpoint. */
const rr_lease_t *rr_lease_table_rows(const rr_lease_table_t *t);

/* NULL when the subscription has no owner. */
const rr_lease_t *rr_lease_table_find(const rr_lease_table_t *t, uint32_t topic_id,
                                      const char *name);

/* How many rows the topic has. */
size_t rr_lease_table_count_topic(const rr_lease_table_t *t, uint32_t topic_id);

/* Remove every row of the topic. Returns how many rows went. */
size_t rr_lease_table_drop_topic(rr_lease_table_t *t, uint32_t topic_id);

/* Make the node and session the owner, replacing any other. RR_ERR_LIMIT: a new row, table full. */
rr_status_t rr_lease_table_assign(rr_lease_table_t *t, uint32_t topic_id, const char *name,
                                  uint32_t owner_node, uint64_t owner_session);

/*
 * Remove the row when the node and session are still the owner. RR_ERR_NOT_FOUND when there is no
 * row, RR_ERR_CONFLICT when another owner holds it (the table is not touched).
 */
rr_status_t rr_lease_table_release(rr_lease_table_t *t, uint32_t topic_id, const char *name,
                                   uint32_t owner_node, uint64_t owner_session);

#endif
