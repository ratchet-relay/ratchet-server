/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/core/arena.h"

#include <stdatomic.h>
#include <stdbool.h>

#define MAX_ALIGN 64u

typedef struct arena_chunk {
	struct arena_chunk *next;
	size_t cap;
	size_t used;
} arena_chunk_t;

#define CHUNK_HDR ((sizeof(arena_chunk_t) + 15u) & ~(size_t) 15u)

struct rr_arena {
	rr_mem_tag_t tag;
	size_t chunk_bytes;
	size_t max_bytes;
	arena_chunk_t *head;
	arena_chunk_t *first;
	_Atomic uint64_t used;
	_Atomic uint64_t reserved;
	_Atomic uint64_t peak;
	_Atomic uint32_t chunks;
	_Atomic uint64_t denied;
};

static void store(_Atomic uint64_t *c, uint64_t v)
{
	atomic_store_explicit(c, v, memory_order_relaxed);
}

static uint64_t load(const _Atomic uint64_t *c)
{
	return atomic_load_explicit(c, memory_order_relaxed);
}

static unsigned char *chunk_data(arena_chunk_t *c)
{
	return (unsigned char *) c + CHUNK_HDR;
}

static arena_chunk_t *chunk_new(rr_arena_t *a, size_t cap)
{
	if (cap > SIZE_MAX - CHUNK_HDR) {
		return NULL;
	}

	uint64_t total = (uint64_t) cap + CHUNK_HDR;

	if (a->max_bytes != 0 && load(&a->reserved) + total > a->max_bytes) {
		store(&a->denied, load(&a->denied) + 1);
		return NULL;
	}

	arena_chunk_t *c = rr_alloc(a->tag, (size_t) total);

	if (c == NULL) {
		store(&a->denied, load(&a->denied) + 1);
		return NULL;
	}

	c->next = NULL;
	c->cap = cap;
	c->used = 0;
	store(&a->reserved, load(&a->reserved) + total);

	if (load(&a->reserved) > load(&a->peak)) {
		store(&a->peak, load(&a->reserved));
	}

	atomic_store_explicit(&a->chunks, atomic_load_explicit(&a->chunks, memory_order_relaxed) + 1,
	                      memory_order_relaxed);
	return c;
}

rr_status_t rr_arena_create(rr_mem_tag_t tag, size_t chunk_bytes, size_t max_bytes,
                            rr_arena_t **out)
{
	if (out == NULL || (unsigned) tag >= RR_MEM_TAG_COUNT || chunk_bytes == 0) {
		return RR_ERR_INVALID;
	}

	rr_arena_t *a = RR_NEW(tag, rr_arena_t);

	if (a == NULL) {
		return RR_ERR_NOMEM;
	}

	a->tag = tag;
	a->chunk_bytes = chunk_bytes;
	a->max_bytes = max_bytes;
	a->first = chunk_new(a, chunk_bytes);

	if (a->first == NULL) {
		rr_free(a);
		return RR_ERR_NOMEM;
	}

	a->head = a->first;
	*out = a;
	return RR_OK;
}

void rr_arena_destroy(rr_arena_t *arena)
{
	if (arena == NULL) {
		return;
	}

	arena_chunk_t *c = arena->head;

	while (c != NULL) {
		arena_chunk_t *next = c->next;
		rr_free(c);
		c = next;
	}

	rr_free(arena);
}

static bool fits(const arena_chunk_t *c, size_t size, size_t align, size_t *offset)
{
	uintptr_t base = (uintptr_t) ((const unsigned char *) c + CHUNK_HDR);
	uintptr_t aligned = (base + c->used + align - 1) & ~(uintptr_t) (align - 1);
	size_t off = (size_t) (aligned - base);

	if (off > c->cap || size > c->cap - off) {
		return false;
	}

	*offset = off;
	return true;
}

void *rr_arena_alloc(rr_arena_t *arena, size_t size, size_t align)
{
	if (size == 0 || align == 0 || align > MAX_ALIGN || (align & (align - 1)) != 0 ||
	    size > SIZE_MAX - MAX_ALIGN - CHUNK_HDR) {
		return NULL;
	}

	size_t off;

	if (!fits(arena->head, size, align, &off)) {
		size_t cap = size + align > arena->chunk_bytes ? size + align : arena->chunk_bytes;
		arena_chunk_t *c = chunk_new(arena, cap);

		if (c == NULL) {
			return NULL;
		}

		c->next = arena->head;
		arena->head = c;

		if (!fits(c, size, align, &off)) {
			return NULL;
		}
	}

	arena_chunk_t *c = arena->head;
	c->used = off + size;
	store(&arena->used, load(&arena->used) + size);
	return chunk_data(c) + off;
}

void rr_arena_reset(rr_arena_t *arena)
{
	arena_chunk_t *c = arena->head;

	while (c != arena->first) {
		arena_chunk_t *next = c->next;
		store(&arena->reserved, load(&arena->reserved) - (c->cap + CHUNK_HDR));
		atomic_fetch_sub_explicit(&arena->chunks, 1, memory_order_relaxed);
		rr_free(c);
		c = next;
	}

	arena->first->used = 0;
	arena->head = arena->first;
	store(&arena->used, 0);
}

void rr_arena_get_stats(const rr_arena_t *arena, rr_arena_stats_t *out)
{
	out->used_bytes = load(&arena->used);
	out->reserved_bytes = load(&arena->reserved);
	out->peak_reserved_bytes = load(&arena->peak);
	out->chunks = atomic_load_explicit(&arena->chunks, memory_order_relaxed);
	out->denied_calls = load(&arena->denied);
}
