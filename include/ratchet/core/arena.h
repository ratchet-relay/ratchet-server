/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_ARENA_H
#define RR_ARENA_H

#include "ratchet/core/mem.h"
#include "ratchet/core/status.h"

/* Bump allocator for data with one lifetime, such as the messages of one transaction. */
/* One owner thread only. Individual allocations cannot be freed. */
typedef struct rr_arena rr_arena_t;

typedef struct rr_arena_stats {
	uint64_t used_bytes;
	uint64_t reserved_bytes;
	uint64_t peak_reserved_bytes;
	uint32_t chunks;
	uint64_t denied_calls;
} rr_arena_stats_t;

/* max_bytes caps the reserved bytes. 0 means no cap beyond the memory limits. */
rr_status_t rr_arena_create(rr_mem_tag_t tag, size_t chunk_bytes, size_t max_bytes,
                            rr_arena_t **out);
void rr_arena_destroy(rr_arena_t *arena);

/* align must be a power of two up to 64. Returns NULL for size 0 or when a limit is hit. */
void *rr_arena_alloc(rr_arena_t *arena, size_t size, size_t align);
/* Frees every chunk except the first. All earlier pointers become invalid. */
void rr_arena_reset(rr_arena_t *arena);

void rr_arena_get_stats(const rr_arena_t *arena, rr_arena_stats_t *out);

#endif
