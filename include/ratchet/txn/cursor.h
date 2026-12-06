/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_TXN_CURSOR_H
#define RR_TXN_CURSOR_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/core/topic_name.h"

/*
 * The replicated cursors of one group: one row per subscription (topic id and name) with a
 * generation and a value, the topic sequence of the last message acked. A subscription with no row
 * has generation 0 and value 0. The apply step owns the table and the Raft thread reads it. Not
 * thread safe. Rows are sorted by topic id and name.
 */
typedef struct rr_cursor_table rr_cursor_table_t;

/* The most rows. A guess until the benchmark. */
#define RR_CURSOR_ROWS_MAX 65536u

typedef struct rr_cursor {
	uint32_t topic_id;
	uint32_t generation;
	uint64_t value;
	char name[RR_TOPIC_NAME_MAX];
} rr_cursor_t;

rr_status_t rr_cursor_table_create(rr_cursor_table_t **out);
void rr_cursor_table_destroy(rr_cursor_table_t *t);

/* Replace the table with a saved one. RR_ERR_CORRUPT for rows out of order or a bad row. */
rr_status_t rr_cursor_table_load(rr_cursor_table_t *t, const rr_cursor_t *rows, size_t count);

/* Drop every row. The memory stays for the next rows. */
void rr_cursor_table_clear(rr_cursor_table_t *t);

size_t rr_cursor_table_count(const rr_cursor_table_t *t);

/* NULL when i is out of range. Valid until the next change. */
const rr_cursor_t *rr_cursor_table_row(const rr_cursor_table_t *t, size_t i);

/* The rows in order, or NULL for an empty table. For the checkpoint. */
const rr_cursor_t *rr_cursor_table_rows(const rr_cursor_table_t *t);

/* NULL when the subscription has no row. */
const rr_cursor_t *rr_cursor_table_find(const rr_cursor_table_t *t, uint32_t topic_id,
                                        const char *name);

/* How many rows the topic has. */
size_t rr_cursor_table_count_topic(const rr_cursor_table_t *t, uint32_t topic_id);

/* Remove every row of the topic. Returns how many rows went. */
size_t rr_cursor_table_drop_topic(rr_cursor_table_t *t, uint32_t topic_id);

/*
 * Merge an UPDATE. A higher generation replaces the row, even with a lower value. The same
 * generation keeps the larger value. RR_ERR_CONFLICT for a lower generation than the row has (a
 * stale update: the table is not touched). RR_ERR_LIMIT for a new row in a full table.
 */
rr_status_t rr_cursor_table_update(rr_cursor_table_t *t, uint32_t topic_id, const char *name,
                                   uint32_t generation, uint64_t value);

/*
 * Apply a SET from a SEEK: the row must have generation expected (0 when it has no row), and it
 * gets generation expected + 1 and the value, which may be lower than before. RR_ERR_CONFLICT when
 * the generation differs, RR_ERR_LIMIT for a new row in a full table.
 */
rr_status_t rr_cursor_table_set(rr_cursor_table_t *t, uint32_t topic_id, const char *name,
                                uint32_t expected, uint64_t value);

/*
 * Bump the generation for a takeover: the row must have generation expected (0 when it has no
 * row), and it gets expected + 1 and keeps its value (0 for a new row). RR_ERR_CONFLICT when the
 * generation differs, RR_ERR_LIMIT for a new row in a full table.
 */
rr_status_t rr_cursor_table_bump(rr_cursor_table_t *t, uint32_t topic_id, const char *name,
                                 uint32_t expected);

#endif
