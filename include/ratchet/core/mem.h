/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_MEM_H
#define RR_MEM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Every heap allocation in Ratchet Relay goes through this module. */

typedef enum rr_mem_tag {
	RR_MEM_MISC = 0,
	RR_MEM_CONFIG,
	RR_MEM_NET,
	RR_MEM_TXLOG,
	RR_MEM_SEGMENT,
	RR_MEM_INDEX,
	RR_MEM_DELIVERY,
	RR_MEM_CRYPTO,
	RR_MEM_CONSENSUS,
	RR_MEM_TXN,
	RR_MEM_EXT,
	RR_MEM_CLIENT,
	RR_MEM_SNAPSHOT,
	RR_MEM_TAG_COUNT
} rr_mem_tag_t;

typedef struct rr_mem_stats {
	uint64_t used_bytes;
	uint64_t peak_bytes;
	uint64_t limit_bytes;
	uint64_t alloc_calls;
	uint64_t free_calls;
	uint64_t bytes_allocated_total;
	uint64_t denied_calls;
} rr_mem_stats_t;

/* Each allocation costs RR_MEM_HEADER_BYTES more than the requested size. */
#define RR_MEM_HEADER_BYTES 16u

/* Limits count header bytes. A limit of 0 means unlimited. Callable at any time. */
/* The global limit and the total statistics cover every tag except RR_MEM_EXT. */
void rr_mem_set_limit(uint64_t bytes);
void rr_mem_set_tag_limit(rr_mem_tag_t tag, uint64_t bytes);

/* Count bytes that are not a heap allocation, against the tag limit. False when over the limit. */
bool rr_mem_charge(rr_mem_tag_t tag, uint64_t bytes);
void rr_mem_uncharge(rr_mem_tag_t tag, uint64_t bytes);

/* Requested size of a live allocation, without the header. NULL gives 0. */
size_t rr_mem_size(const void *ptr);

/* Return NULL when the size is 0, the limit is hit, or the system is out of memory. */
void *rr_alloc(rr_mem_tag_t tag, size_t size);
void *rr_zalloc(rr_mem_tag_t tag, size_t count, size_t size);
/* The tag must match the tag of a non-NULL pointer. Size 0 frees the pointer and returns NULL. */
void *rr_realloc(rr_mem_tag_t tag, void *ptr, size_t size);
void rr_free(void *ptr);

#define RR_NEW(tag, type) ((type *) rr_zalloc((tag), 1, sizeof(type)))

void rr_mem_get_stats(rr_mem_tag_t tag, rr_mem_stats_t *out);
void rr_mem_get_total_stats(rr_mem_stats_t *out);
const char *rr_mem_tag_name(rr_mem_tag_t tag);

#endif
