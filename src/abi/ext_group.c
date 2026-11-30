#include <stdbool.h>
#include <string.h>

#include "core/log.h"
#include "core/mem.h"
#include "ext_manager_internal.h"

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
};

_Static_assert(RR_EXT_CHUNK_BYTES % ALIGN == 0, "chunks keep the alignment");

static size_t round_up(size_t n)
{
	return (n + ALIGN - 1u) / ALIGN * ALIGN;
}

#define RUN_HEAD round_up(sizeof(run_head_t))
#define ALLOC_HEAD round_up(sizeof(alloc_head_t))
#define GROUP_BYTES round_up(sizeof(struct rr_ext_group))

static ext_region_t *region_of(void *host_ctx)
{
	ext_region_t *r = &((ext_slot_t *) host_ctx)->region;

	return r->ready ? r : NULL;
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

	if (n == 0 || n > r->chunks || rr_mutex_lock(&r->mu) != RR_OK) {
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

			if (rr_region_commit(&r->mem, off, n * RR_EXT_CHUNK_BYTES) == RR_OK) {
				memset(r->used + start, 1, n);
				r->live_chunks += n;
				run = (run_head_t *) (r->mem.base + off);
				run->next = NULL;
				run->chunks = n;
			}

			break;
		}
	}

	rr_mutex_unlock(&r->mu);
	return run;
}

static void return_run(ext_region_t *r, size_t first, size_t n)
{
	if (rr_mutex_lock(&r->mu) != RR_OK) {
		return;
	}

	if (rr_region_decommit(&r->mem, first * RR_EXT_CHUNK_BYTES, n * RR_EXT_CHUNK_BYTES) == RR_OK) {
		memset(r->used + first, 0, n);
		r->live_chunks -= n;
	}

	rr_mutex_unlock(&r->mu);
}

static rr_ext_group_t *group_create(void *host_ctx)
{
	ext_region_t *r = region_of(host_ctx);
	run_head_t *run = r != NULL ? take_run(r, 1) : NULL;

	if (run == NULL) {
		return NULL;
	}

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

	if (size == 0 || !group_ok(r, g)) {
		return NULL;
	}

	void *p = group_take(r, g, size);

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

static void group_destroy(void *host_ctx, rr_ext_group_t *group)
{
	ext_region_t *r = region_of(host_ctx);
	struct rr_ext_group *g = group;

	if (!group_ok(r, g)) {
		return;
	}

	run_head_t *run = &g->head;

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

void rr_ext_region_init(ext_slot_t *slot)
{
	ext_region_t *r = &slot->region;
	bool mu = rr_mutex_init(&r->mu) == RR_OK;

	if (mu && RR_EXT_CHUNK_BYTES % rr_region_page_bytes() == 0 &&
	    rr_region_reserve(&r->mem, RR_EXT_REGION_FLOOR) == RR_OK) {
		r->chunks = r->mem.bytes / RR_EXT_CHUNK_BYTES;
		r->used = rr_zalloc(RR_MEM_EXT, r->chunks, 1u);
		r->ready = r->used != NULL;
	}

	if (!r->ready) {
		rr_region_release(&r->mem);
		rr_free(r->used);
		r->used = NULL;

		if (mu) {
			rr_mutex_destroy(&r->mu);
		}

		RR_LOG_WARN("cannot reserve the memory region (extension = %s)", slot->name);
	}
}

void rr_ext_region_destroy(ext_slot_t *slot)
{
	ext_region_t *r = &slot->region;

	if (!r->ready) {
		return;
	}

	if (r->live_groups != 0) {
		RR_LOG_WARN("the extension left %llu allocation groups undestroyed, %llu bytes "
		            "(extension = %s)",
		            (unsigned long long) r->live_groups,
		            (unsigned long long) (r->live_chunks * RR_EXT_CHUNK_BYTES), slot->name);
	}

	rr_region_release(&r->mem);
	rr_free(r->used);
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
