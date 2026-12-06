/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_TXN_STANDBY_H
#define RR_TXN_STANDBY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/core/topic_name.h"

/*
 * An ordered list of the connections that want the active role of a subscription (topic id and
 * name): one entry per node and session. It is memory only and not replicated. Entries are sorted
 * by topic id and name, and in arrival order inside one subscription, so the first entry of a
 * subscription is the oldest. Not thread safe.
 */
typedef struct rr_standby_list rr_standby_list_t;

/* The most entries. A guess until the benchmark. */
#define RR_STANDBY_MAX 65536u

typedef struct rr_standby {
	uint32_t topic_id;
	uint32_t node;
	uint64_t session;
	char name[RR_TOPIC_NAME_MAX];
	uint64_t seen_us; /* monotonic time of the last rr_standby_touch, 0 for none */
} rr_standby_t;

rr_status_t rr_standby_create(rr_standby_list_t **out);
void rr_standby_destroy(rr_standby_list_t *l);

/* Drop every entry. The memory stays. */
void rr_standby_clear(rr_standby_list_t *l);

size_t rr_standby_count(const rr_standby_list_t *l);

/* NULL when i is out of range. Valid until the next change. */
const rr_standby_t *rr_standby_at(const rr_standby_list_t *l, size_t i);

/* Add at the end of the subscription. RR_OK when the entry is there already. RR_ERR_LIMIT: full. */
rr_status_t rr_standby_add(rr_standby_list_t *l, uint32_t topic_id, const char *name, uint32_t node,
                           uint64_t session);

/* RR_ERR_NOT_FOUND when the entry is not there. */
rr_status_t rr_standby_remove(rr_standby_list_t *l, uint32_t topic_id, const char *name,
                              uint32_t node, uint64_t session);

/* Set seen_us of the entry. RR_ERR_NOT_FOUND when the entry is not there. */
rr_status_t rr_standby_touch(rr_standby_list_t *l, uint32_t topic_id, const char *name,
                             uint32_t node, uint64_t session, uint64_t now_us);

bool rr_standby_contains(const rr_standby_list_t *l, uint32_t topic_id, const char *name,
                         uint32_t node, uint64_t session);

/* The oldest entry of the subscription, or NULL when it has none. */
const rr_standby_t *rr_standby_first(const rr_standby_list_t *l, uint32_t topic_id,
                                     const char *name);

#endif
