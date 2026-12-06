/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>

#include "consensus_internal.h"
#include "raft.h"
#include "ratchet/consensus/consensus.h"
#include "ratchet/core/mem.h"

static bool g_initialized;

static void *hook_malloc(size_t size)
{
	return rr_alloc(RR_MEM_CONSENSUS, size);
}

static void *hook_calloc(size_t count, size_t size)
{
	return rr_zalloc(RR_MEM_CONSENSUS, count, size);
}

static void *hook_realloc(void *ptr, size_t size)
{
	return rr_realloc(RR_MEM_CONSENSUS, ptr, size);
}

static void hook_free(void *ptr)
{
	rr_free(ptr);
}

void rr_consensus_init(void)
{
	/* A group can open while other threads use the hooks: never write them again. */
	if (g_initialized) {
		return;
	}

	raft_set_heap_functions(hook_malloc, hook_calloc, hook_realloc, hook_free);
	g_initialized = true;
}

bool rr_consensus_is_initialized(void)
{
	return g_initialized;
}
