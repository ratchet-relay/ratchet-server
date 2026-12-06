/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_POOL_H
#define RR_POOL_H

#include "ratchet/core/mem.h"
#include "ratchet/core/status.h"

/* Fixed-size object pool. One owner thread calls get and put. Any thread may call put_remote. */
typedef struct rr_pool rr_pool_t;

typedef struct rr_pool_config {
	rr_mem_tag_t tag;
	size_t object_size;
	uint32_t objects_per_slab;
	uint32_t max_slabs;
} rr_pool_config_t;

typedef struct rr_pool_stats {
	uint64_t object_size;
	uint64_t slots_total;
	uint64_t slots_in_use;
	uint32_t slabs;
	uint32_t max_slabs;
	uint64_t get_calls;
	uint64_t put_calls;
	uint64_t remote_put_calls;
	uint64_t exhausted_calls;
} rr_pool_stats_t;

/* Slabs come from rr_alloc and count against the memory limits. Slots are 16-byte aligned. */
rr_status_t rr_pool_create(const rr_pool_config_t *cfg, rr_pool_t **out);
void rr_pool_destroy(rr_pool_t *pool);

/* Owner thread only. Returns NULL when the pool is full or the memory limit is hit. */
void *rr_pool_get(rr_pool_t *pool);
/* Owner thread only. */
void rr_pool_put(rr_pool_t *pool, void *obj);
/* Any thread. The owner reuses the slot on a later rr_pool_get. */
void rr_pool_put_remote(rr_pool_t *pool, void *obj);

void rr_pool_get_stats(const rr_pool_t *pool, rr_pool_stats_t *out);

#endif
