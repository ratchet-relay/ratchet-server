#include "ratchet/core/mem.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "ratchet/core/assert.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/stats.h"

#define MAGIC_LIVE 0x4c514d45u
#define MAGIC_FREED 0xdeadf4eeu

typedef struct mem_header {
	uint64_t size;
	uint32_t tag;
	uint32_t magic;
} mem_header_t;

_Static_assert(sizeof(mem_header_t) == RR_MEM_HEADER_BYTES, "header must stay 16 bytes");

typedef struct mem_state {
	_Alignas(RR_CACHELINE) _Atomic uint64_t used;
	_Atomic uint64_t limit;
	_Atomic uint64_t peak;
	_Atomic uint64_t allocs;
	_Atomic uint64_t frees;
	_Atomic uint64_t bytes_total;
	_Atomic uint64_t denied;
} mem_state_t;

static mem_state_t g_total;
static mem_state_t g_tags[RR_MEM_TAG_COUNT];

static bool try_reserve(_Atomic uint64_t *used, uint64_t limit, uint64_t n)
{
	uint64_t cur = atomic_load_explicit(used, memory_order_relaxed);

	do {
		if (limit != 0 && (n > limit || cur > limit - n)) {
			return false;
		}
	} while (!atomic_compare_exchange_weak_explicit(used, &cur, cur + n, memory_order_relaxed,
	                                                memory_order_relaxed));

	return true;
}

static void raise_peak(mem_state_t *s)
{
	uint64_t used = atomic_load_explicit(&s->used, memory_order_relaxed);
	uint64_t peak = atomic_load_explicit(&s->peak, memory_order_relaxed);

	while (used > peak && !atomic_compare_exchange_weak_explicit(
	                          &s->peak, &peak, used, memory_order_relaxed, memory_order_relaxed)) {
	}
}

static void count_denied(mem_state_t *tag_state)
{
	atomic_fetch_add_explicit(&tag_state->denied, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&g_total.denied, 1, memory_order_relaxed);
}

static bool in_global(rr_mem_tag_t tag)
{
	return tag != RR_MEM_EXT;
}

static bool reserve(rr_mem_tag_t tag, uint64_t n)
{
	mem_state_t *t = &g_tags[tag];
	bool global = in_global(tag);

	if (global && !try_reserve(&g_total.used,
	                           atomic_load_explicit(&g_total.limit, memory_order_relaxed), n)) {
		count_denied(t);
		return false;
	}

	if (!try_reserve(&t->used, atomic_load_explicit(&t->limit, memory_order_relaxed), n)) {
		if (global) {
			atomic_fetch_sub_explicit(&g_total.used, n, memory_order_relaxed);
		}

		count_denied(t);
		return false;
	}

	if (global) {
		raise_peak(&g_total);
	}

	raise_peak(t);
	rr_gauge_add(&rr_stats_global()->memory_used_bytes, (int64_t) n);
	return true;
}

static void release(rr_mem_tag_t tag, uint64_t n)
{
	atomic_fetch_sub_explicit(&g_tags[tag].used, n, memory_order_relaxed);

	if (in_global(tag)) {
		atomic_fetch_sub_explicit(&g_total.used, n, memory_order_relaxed);
	}

	rr_gauge_add(&rr_stats_global()->memory_used_bytes, -(int64_t) n);
}

static void count_alloc(rr_mem_tag_t tag, uint64_t bytes)
{
	atomic_fetch_add_explicit(&g_tags[tag].allocs, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&g_total.allocs, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&g_tags[tag].bytes_total, bytes, memory_order_relaxed);
	atomic_fetch_add_explicit(&g_total.bytes_total, bytes, memory_order_relaxed);
}

static mem_header_t *header_of(void *ptr)
{
	mem_header_t *h = (mem_header_t *) ptr - 1;
	RR_ASSERT(h->magic == MAGIC_LIVE);
	RR_ASSERT(h->tag < RR_MEM_TAG_COUNT);
	return h;
}

void rr_mem_set_limit(uint64_t bytes)
{
	atomic_store_explicit(&g_total.limit, bytes, memory_order_relaxed);
}

void rr_mem_set_tag_limit(rr_mem_tag_t tag, uint64_t bytes)
{
	if ((unsigned) tag < RR_MEM_TAG_COUNT) {
		atomic_store_explicit(&g_tags[tag].limit, bytes, memory_order_relaxed);
	}
}

bool rr_mem_charge(rr_mem_tag_t tag, uint64_t bytes)
{
	if ((unsigned) tag >= RR_MEM_TAG_COUNT) {
		return false;
	}

	return reserve(tag, bytes);
}

void rr_mem_uncharge(rr_mem_tag_t tag, uint64_t bytes)
{
	if ((unsigned) tag < RR_MEM_TAG_COUNT) {
		release(tag, bytes);
	}
}

size_t rr_mem_size(const void *ptr)
{
	if (ptr == NULL) {
		return 0;
	}

	const mem_header_t *h = (const mem_header_t *) ptr - 1;
	RR_ASSERT(h->magic == MAGIC_LIVE);
	return (size_t) h->size;
}

void *rr_alloc(rr_mem_tag_t tag, size_t size)
{
	if ((unsigned) tag >= RR_MEM_TAG_COUNT || size == 0 || size > SIZE_MAX - RR_MEM_HEADER_BYTES) {
		return NULL;
	}

	uint64_t total = (uint64_t) size + RR_MEM_HEADER_BYTES;

	if (!reserve(tag, total)) {
		return NULL;
	}

	mem_header_t *h = malloc((size_t) total);

	if (h == NULL) {
		release(tag, total);
		return NULL;
	}

	h->size = size;
	h->tag = (uint32_t) tag;
	h->magic = MAGIC_LIVE;
	count_alloc(tag, total);
	return h + 1;
}

void *rr_zalloc(rr_mem_tag_t tag, size_t count, size_t size)
{
	if (size != 0 && count > SIZE_MAX / size) {
		return NULL;
	}

	void *p = rr_alloc(tag, count * size);

	if (p != NULL) {
		memset(p, 0, count * size);
	}

	return p;
}

void *rr_realloc(rr_mem_tag_t tag, void *ptr, size_t size)
{
	if (ptr == NULL) {
		return rr_alloc(tag, size);
	}

	mem_header_t *h = header_of(ptr);
	RR_ASSERT(h->tag == (uint32_t) tag);

	if (size == 0) {
		rr_free(ptr);
		return NULL;
	}

	if (size > SIZE_MAX - RR_MEM_HEADER_BYTES) {
		return NULL;
	}

	uint64_t old_size = h->size;
	bool grow = size > old_size;
	uint64_t delta = grow ? size - old_size : old_size - size;

	if (grow && !reserve(tag, delta)) {
		return NULL;
	}

	mem_header_t *nh = realloc(h, size + RR_MEM_HEADER_BYTES);

	if (nh == NULL) {
		if (grow) {
			release(tag, delta);
		}

		return NULL;
	}

	if (grow) {
		count_alloc(tag, delta);
	} else {
		release(tag, delta);
	}

	nh->size = size;
	return nh + 1;
}

void rr_free(void *ptr)
{
	if (ptr == NULL) {
		return;
	}

	mem_header_t *h = header_of(ptr);
	rr_mem_tag_t tag = (rr_mem_tag_t) h->tag;
	uint64_t total = h->size + RR_MEM_HEADER_BYTES;
	h->magic = MAGIC_FREED;
	atomic_fetch_add_explicit(&g_tags[tag].frees, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&g_total.frees, 1, memory_order_relaxed);
	release(tag, total);
	free(h);
}

static void snapshot(const mem_state_t *s, rr_mem_stats_t *out)
{
	out->used_bytes = atomic_load_explicit(&s->used, memory_order_relaxed);
	out->peak_bytes = atomic_load_explicit(&s->peak, memory_order_relaxed);
	out->limit_bytes = atomic_load_explicit(&s->limit, memory_order_relaxed);
	out->alloc_calls = atomic_load_explicit(&s->allocs, memory_order_relaxed);
	out->free_calls = atomic_load_explicit(&s->frees, memory_order_relaxed);
	out->bytes_allocated_total = atomic_load_explicit(&s->bytes_total, memory_order_relaxed);
	out->denied_calls = atomic_load_explicit(&s->denied, memory_order_relaxed);
}

void rr_mem_get_stats(rr_mem_tag_t tag, rr_mem_stats_t *out)
{
	if ((unsigned) tag < RR_MEM_TAG_COUNT) {
		snapshot(&g_tags[tag], out);
	}
}

void rr_mem_get_total_stats(rr_mem_stats_t *out)
{
	snapshot(&g_total, out);
}

const char *rr_mem_tag_name(rr_mem_tag_t tag)
{
	static const char *const names[RR_MEM_TAG_COUNT] = {"misc",      "config", "net",      "txlog",
	                                                    "segment",   "index",  "delivery", "crypto",
	                                                    "consensus", "txn",    "ext",
	                                                    "client"};
	return (unsigned) tag < RR_MEM_TAG_COUNT ? names[tag] : "unknown";
}
