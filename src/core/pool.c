/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/core/pool.h"

#include <stdatomic.h>
#include <stdbool.h>

#include "ratchet/core/macros.h"

#define SLOT_ALIGN 16u

typedef struct pool_node {
	struct pool_node *next;
} pool_node_t;

struct rr_pool {
	rr_mem_tag_t tag;
	size_t stride;
	size_t slab_bytes;
	uint32_t per_slab;
	uint32_t max_slabs;
	void **slabs;
	uint32_t slab_count;
	pool_node_t *free_head;
	_Atomic uint32_t slabs_stat;
	_Atomic uint64_t gets;
	_Atomic uint64_t puts;
	_Atomic uint64_t exhausted;
	char pad_before[RR_CACHELINE];
	_Atomic(pool_node_t *) remote_head;
	_Atomic uint64_t remote_puts;
	char pad_after[RR_CACHELINE];
};

/* Only the owner thread writes these counters, so a load and store replaces an atomic add. */
static void owner_inc(_Atomic uint64_t *c)
{
	atomic_store_explicit(c, atomic_load_explicit(c, memory_order_relaxed) + 1,
	                      memory_order_relaxed);
}

rr_status_t rr_pool_create(const rr_pool_config_t *cfg, rr_pool_t **out)
{
	if (cfg == NULL || out == NULL || (unsigned) cfg->tag >= RR_MEM_TAG_COUNT ||
	    cfg->object_size == 0 || cfg->objects_per_slab == 0 || cfg->max_slabs == 0 ||
	    cfg->object_size > SIZE_MAX - SLOT_ALIGN) {
		return RR_ERR_INVALID;
	}

	size_t stride = (cfg->object_size + SLOT_ALIGN - 1) & ~(size_t) (SLOT_ALIGN - 1);

	if (stride > (SIZE_MAX - RR_MEM_HEADER_BYTES) / cfg->objects_per_slab) {
		return RR_ERR_INVALID;
	}

	rr_pool_t *p = RR_NEW(cfg->tag, rr_pool_t);

	if (p == NULL) {
		return RR_ERR_NOMEM;
	}

	p->slabs = rr_zalloc(cfg->tag, cfg->max_slabs, sizeof(void *));

	if (p->slabs == NULL) {
		rr_free(p);
		return RR_ERR_NOMEM;
	}

	p->tag = cfg->tag;
	p->stride = stride;
	p->slab_bytes = stride * cfg->objects_per_slab;
	p->per_slab = cfg->objects_per_slab;
	p->max_slabs = cfg->max_slabs;
	*out = p;
	return RR_OK;
}

void rr_pool_destroy(rr_pool_t *pool)
{
	if (pool == NULL) {
		return;
	}

	for (uint32_t i = 0; i < pool->slab_count; i++) {
		rr_free(pool->slabs[i]);
	}

	rr_free(pool->slabs);
	rr_free(pool);
}

static bool grow(rr_pool_t *p)
{
	if (p->slab_count == p->max_slabs) {
		return false;
	}

	unsigned char *slab = rr_alloc(p->tag, p->slab_bytes);

	if (slab == NULL) {
		return false;
	}

	p->slabs[p->slab_count++] = slab;
	atomic_store_explicit(&p->slabs_stat, p->slab_count, memory_order_relaxed);

	for (uint32_t i = p->per_slab; i > 0; i--) {
		pool_node_t *n = (pool_node_t *) (void *) (slab + (size_t) (i - 1) * p->stride);
		n->next = p->free_head;
		p->free_head = n;
	}

	return true;
}

void *rr_pool_get(rr_pool_t *pool)
{
	if (pool->free_head == NULL) {
		pool->free_head = atomic_exchange_explicit(&pool->remote_head, NULL, memory_order_acquire);
	}

	if (pool->free_head == NULL && !grow(pool)) {
		owner_inc(&pool->exhausted);
		return NULL;
	}

	pool_node_t *n = pool->free_head;
	pool->free_head = n->next;
	owner_inc(&pool->gets);
	return n;
}

void rr_pool_put(rr_pool_t *pool, void *obj)
{
	pool_node_t *n = obj;
	n->next = pool->free_head;
	pool->free_head = n;
	owner_inc(&pool->puts);
}

void rr_pool_put_remote(rr_pool_t *pool, void *obj)
{
	pool_node_t *n = obj;
	pool_node_t *head = atomic_load_explicit(&pool->remote_head, memory_order_relaxed);

	do {
		n->next = head;
	} while (!atomic_compare_exchange_weak_explicit(&pool->remote_head, &head, n,
	                                                memory_order_release, memory_order_relaxed));

	atomic_fetch_add_explicit(&pool->remote_puts, 1, memory_order_relaxed);
}

void rr_pool_get_stats(const rr_pool_t *pool, rr_pool_stats_t *out)
{
	uint64_t gets = atomic_load_explicit(&pool->gets, memory_order_relaxed);
	uint64_t puts = atomic_load_explicit(&pool->puts, memory_order_relaxed);
	uint64_t remote = atomic_load_explicit(&pool->remote_puts, memory_order_relaxed);
	uint32_t slabs = atomic_load_explicit(&pool->slabs_stat, memory_order_relaxed);
	out->object_size = pool->stride;
	out->slots_total = (uint64_t) slabs * pool->per_slab;
	out->slots_in_use = gets > puts + remote ? gets - puts - remote : 0;
	out->slabs = slabs;
	out->max_slabs = pool->max_slabs;
	out->get_calls = gets;
	out->put_calls = puts + remote;
	out->remote_put_calls = remote;
	out->exhausted_calls = atomic_load_explicit(&pool->exhausted, memory_order_relaxed);
}
