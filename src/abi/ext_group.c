/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "ext_manager_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"

#define ALIGN 16u
#define GROUP_MAGIC 0x52524758u

/* Each run of chunks starts with this header. A group is its own first run. */
typedef struct run_head {
	struct run_head *next;
	size_t chunks;
} run_head_t;

/* In front of every allocation, so a later free-list or size check can find its owner. */
typedef struct alloc_head {
	struct rr_ext_group *group;
	size_t size;
} alloc_head_t;

struct rr_ext_group {
	run_head_t head; /* must be first: the group sits at the start of its first run */
	ext_region_t *region;
	uint8_t *cur; /* the next free byte of the current chunk */
	size_t left;  /* bytes left in the current chunk */
	run_head_t *tail;
	uint32_t magic;
	bool adopted; /* a cell owns the group: no allocation, no destroy by the extension */
};

_Static_assert(RR_EXT_CHUNK_BYTES % ALIGN == 0, "chunks keep the alignment");

static size_t round_up(size_t n)
{
	return (n + ALIGN - 1u) / ALIGN * ALIGN;
}

#define RUN_HEAD round_up(sizeof(run_head_t))
#define ALLOC_HEAD round_up(sizeof(alloc_head_t))
#define GROUP_BYTES round_up(sizeof(struct rr_ext_group))

/* The region of the slot when it exists. It is made at the first group_create only. */
static ext_region_t *region_of(void *host_ctx)
{
	ext_region_t *r = &((ext_slot_t *) host_ctx)->region;

	return atomic_load_explicit(&r->ready, memory_order_acquire) ? r : NULL;
}

/* Reserve the address space, the size of the pool, and halve it while the system refuses. */
static bool region_build(ext_region_t *r)
{
	if (RR_EXT_CHUNK_BYTES % rr_region_page_bytes() != 0) {
		return false;
	}

	uint64_t want = r->pool_bytes / RR_EXT_CHUNK_BYTES * RR_EXT_CHUNK_BYTES;

	want = want < RR_EXT_REGION_MIN ? RR_EXT_REGION_MIN : want;
	want = want > SIZE_MAX / 2u ? SIZE_MAX / 2u / RR_EXT_CHUNK_BYTES * RR_EXT_CHUNK_BYTES : want;

	while (rr_region_reserve(&r->mem, (size_t) want) != RR_OK) {
		uint64_t next = want / 2u / RR_EXT_CHUNK_BYTES * RR_EXT_CHUNK_BYTES;

		if (next < RR_EXT_REGION_MIN) {
			return false;
		}

		RR_LOG_WARN("cannot reserve %llu KB of address space, trying %llu KB (extension = %s)",
		            (unsigned long long) (want / 1024u), (unsigned long long) (next / 1024u),
		            r->slot->name);
		want = next;
	}

	r->chunks = r->mem.bytes / RR_EXT_CHUNK_BYTES;
	r->used = rr_zalloc(RR_MEM_EXT, r->chunks, 1u);

	if (r->used == NULL) {
		rr_region_release(&r->mem);
		return false;
	}

	return true;
}

static ext_region_t *region_make(void *host_ctx)
{
	ext_region_t *r = &((ext_slot_t *) host_ctx)->region;

	if (!r->mu_ready || rr_mutex_lock(&r->mu) != RR_OK) {
		return NULL;
	}

	if (!atomic_load_explicit(&r->ready, memory_order_relaxed) && !r->failed) {
		if (region_build(r)) {
			atomic_store_explicit(&r->ready, true, memory_order_release);
		} else {
			r->failed = true;
			RR_LOG_WARN("cannot reserve the memory region, status %d (extension = %s)",
			            (int) RR_ERR_NOMEM, r->slot->name);
		}
	}

	bool ok = atomic_load_explicit(&r->ready, memory_order_relaxed);

	rr_mutex_unlock(&r->mu);
	return ok ? r : NULL;
}

static bool in_region(const ext_region_t *r, const void *p)
{
	const uint8_t *b = p;

	return b >= r->mem.base && b < r->mem.base + r->chunks * RR_EXT_CHUNK_BYTES;
}

/* The first run of n consecutive free chunks, committed and zeroed. NULL when none fits. */
static run_head_t *take_run(ext_region_t *r, size_t n)
{
	run_head_t *run = NULL;
	uint64_t bytes = (uint64_t) n * RR_EXT_CHUNK_BYTES;

	if (n == 0 || n > r->chunks || rr_mutex_lock(&r->mu) != RR_OK) {
		rr_ext_mem_denied(r->slot, bytes);
		return NULL;
	}

	for (size_t start = 0, len = 0, i = 0; i < r->chunks && run == NULL; i++) {
		if (r->used[i] != 0) {
			len = 0;
			continue;
		}

		start = len == 0 ? i : start;
		len++;

		if (len == n) {
			size_t off = start * RR_EXT_CHUNK_BYTES;

			if (!rr_mem_charge(RR_MEM_EXT, bytes)) {
				break;
			}

			if (rr_region_commit(&r->mem, off, bytes) != RR_OK) {
				rr_mem_uncharge(RR_MEM_EXT, bytes);
				break;
			}

			memset(r->used + start, 1, n);
			r->live_chunks += n;
			run = (run_head_t *) (r->mem.base + off);
			run->next = NULL;
			run->chunks = n;
			break;
		}
	}

	rr_mutex_unlock(&r->mu);

	if (run != NULL) {
		rr_ext_mem_add(r->slot, bytes, 0, true);
	} else {
		rr_ext_mem_denied(r->slot, bytes);
	}

	return run;
}

static void return_run(ext_region_t *r, size_t first, size_t n)
{
	uint64_t bytes = (uint64_t) n * RR_EXT_CHUNK_BYTES;
	bool done = false;

	if (rr_mutex_lock(&r->mu) != RR_OK) {
		return;
	}

	if (rr_region_decommit(&r->mem, first * RR_EXT_CHUNK_BYTES, bytes) == RR_OK) {
		memset(r->used + first, 0, n);
		r->live_chunks -= n;
		rr_mem_uncharge(RR_MEM_EXT, bytes);
		done = true;
	}

	rr_mutex_unlock(&r->mu);

	if (done) {
		rr_ext_mem_sub(r->slot, bytes, true);
	}
}

static rr_ext_group_t *group_create(void *host_ctx)
{
	ext_region_t *r = region_make(host_ctx);
	run_head_t *run = r != NULL ? take_run(r, 1) : NULL;

	if (run == NULL) {
		return NULL;
	}

	rr_ext_mem_call(r->slot, "group_create", 0);

	struct rr_ext_group *g = (struct rr_ext_group *) run;

	g->region = r;
	g->cur = (uint8_t *) run + GROUP_BYTES;
	g->left = RR_EXT_CHUNK_BYTES - GROUP_BYTES;
	g->tail = &g->head;
	g->magic = GROUP_MAGIC;

	if (rr_mutex_lock(&r->mu) == RR_OK) {
		r->live_groups++;
		rr_mutex_unlock(&r->mu);
	}

	return g;
}

static bool group_ok(const ext_region_t *r, const struct rr_ext_group *g)
{
	return r != NULL && g != NULL && in_region(r, g) &&
	       ((size_t) ((const uint8_t *) g - r->mem.base)) % RR_EXT_CHUNK_BYTES == 0 &&
	       g->magic == GROUP_MAGIC && g->region == r;
}

static void *group_take(ext_region_t *r, struct rr_ext_group *g, size_t size)
{
	if (size > r->chunks * RR_EXT_CHUNK_BYTES) {
		rr_ext_mem_denied(r->slot, size);
		return NULL;
	}

	size_t need = round_up(size) + ALLOC_HEAD;
	uint8_t *p;

	if (need <= g->left) {
		p = g->cur;
		g->cur += need;
		g->left -= need;
	} else {
		size_t total = RUN_HEAD + need;
		size_t n = (total + RR_EXT_CHUNK_BYTES - 1u) / RR_EXT_CHUNK_BYTES;
		run_head_t *run = take_run(r, n);

		if (run == NULL) {
			return NULL;
		}

		g->tail->next = run;
		g->tail = run;
		p = (uint8_t *) run + RUN_HEAD;

		if (n == 1) {
			g->cur = p + need;
			g->left = RR_EXT_CHUNK_BYTES - RUN_HEAD - need;
		}
	}

	alloc_head_t *h = (alloc_head_t *) p;

	h->group = g;
	h->size = size;
	return p + ALLOC_HEAD;
}

static void *alloc_in(void *host_ctx, rr_ext_group_t *group, size_t size, bool zero)
{
	ext_region_t *r = region_of(host_ctx);
	struct rr_ext_group *g = group;

	if (size == 0 || !group_ok(r, g) || g->adopted) {
		return NULL;
	}

	void *p = group_take(r, g, size);

	if (p != NULL) {
		rr_ext_mem_add(r->slot, 0, 1, false);
		rr_ext_mem_call(r->slot, zero ? "group_zalloc" : "group_alloc", size);
	}

	if (p != NULL && zero) {
		memset(p, 0, size);
	}

	return p;
}

static void *group_alloc(void *host_ctx, rr_ext_group_t *g, size_t size)
{
	return alloc_in(host_ctx, g, size, false);
}

static void *group_zalloc(void *host_ctx, rr_ext_group_t *g, size_t size)
{
	return alloc_in(host_ctx, g, size, true);
}

static void destroy_group(ext_region_t *r, struct rr_ext_group *g)
{
	run_head_t *run = &g->head;

	rr_ext_mem_call(r->slot, "group_destroy", 0);
	g->magic = 0;

	if (rr_mutex_lock(&r->mu) == RR_OK) {
		r->live_groups--;
		rr_mutex_unlock(&r->mu);
	}

	while (run != NULL) {
		run_head_t *next = run->next;
		size_t first = (size_t) ((uint8_t *) run - r->mem.base) / RR_EXT_CHUNK_BYTES;

		return_run(r, first, run->chunks);
		run = next;
	}
}

static void group_destroy(void *host_ctx, rr_ext_group_t *group)
{
	ext_region_t *r = region_of(host_ctx);
	struct rr_ext_group *g = group;

	if (group_ok(r, g) && !g->adopted) {
		destroy_group(r, g);
	}
}

bool rr_ext_group_adopt(ext_slot_t *s, rr_ext_group_t *group, void *data, size_t len)
{
	ext_region_t *r = region_of(s);
	struct rr_ext_group *g = group;
	const uint8_t *d = data;

	if (!group_ok(r, g) || g->adopted || d == NULL || len == 0 || !in_region(r, d) ||
	    !in_region(r, d + len - 1u)) {
		return false;
	}

	g->adopted = true;
	return true;
}

void rr_ext_group_unadopt(rr_ext_group_t *group)
{
	struct rr_ext_group *g = group;

	g->adopted = false;
}

void rr_ext_group_free(ext_slot_t *s, rr_ext_group_t *group)
{
	ext_region_t *r = region_of(s);
	struct rr_ext_group *g = group;

	if (group_ok(r, g)) {
		destroy_group(r, g);
	}
}

void rr_ext_region_init(ext_slot_t *slot)
{
	ext_region_t *r = &slot->region;

	r->slot = slot;
	r->pool_bytes = slot->owner->pool_bytes;
	r->mu_ready = rr_mutex_init(&r->mu) == RR_OK;
	atomic_store_explicit(&r->ready, false, memory_order_relaxed);
}

void rr_ext_region_destroy(ext_slot_t *slot)
{
	ext_region_t *r = &slot->region;

	if (!r->mu_ready) {
		return;
	}

	if (atomic_load_explicit(&r->ready, memory_order_acquire)) {
		uint64_t held = (uint64_t) r->live_chunks * RR_EXT_CHUNK_BYTES;

		if (r->live_groups != 0) {
			RR_LOG_WARN("the extension left %llu allocation groups undestroyed, %llu bytes "
			            "(extension = %s)",
			            (unsigned long long) r->live_groups, (unsigned long long) held, slot->name);
		}

		rr_mem_uncharge(RR_MEM_EXT, held);
		rr_ext_mem_sub(slot, held, true);
		rr_region_release(&r->mem);
		rr_free(r->used);
	}

	rr_mutex_destroy(&r->mu);
	memset(r, 0, sizeof(*r));
}

void rr_ext_group_fill(rr_ext_host_t *host)
{
	host->group_create = group_create;
	host->group_alloc = group_alloc;
	host->group_zalloc = group_zalloc;
	host->group_destroy = group_destroy;
}
