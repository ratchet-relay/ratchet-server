/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>

#include "ext_manager_internal.h"
#include "ratchet/core/log.h"

#define CELL_MAGIC 0x52524345u
#define VERSION_MAGIC 0x52525645u
#define POISON 0xDD

struct rr_ext_version {
	ext_slot_t *slot;
	struct rr_ext_version *prev;
	struct rr_ext_version *next;
	rr_ext_group_t *group;
	void *data;
	size_t len;
	uint32_t file_version; /* the version of the replicated file that this data is, 0 for none */
	bool absent;           /* the file is not there: data is empty */
	atomic_size_t pins;    /* the pins, plus one while the cell holds this version as current */
	bool current;          /* guarded by the mutex of the cell */
	uint32_t magic;
};

struct rr_ext_cell {
	ext_slot_t *slot;
	struct rr_ext_cell *prev;
	struct rr_ext_cell *next;
	rr_mutex_t mu;
	struct rr_ext_version *cur;
	uint32_t magic;
};

static bool lock_list(ext_slot_t *s)
{
	return s->cell_mu_ready && rr_mutex_lock(&s->cell_mu) == RR_OK;
}

static void unlock_list(ext_slot_t *s)
{
	rr_status_t st = rr_mutex_unlock(&s->cell_mu);

	RR_UNUSED(st);
}

static void version_free(struct rr_ext_version *v)
{
	ext_slot_t *s = v->slot;

	if (lock_list(s)) {
		if (v->prev != NULL) {
			v->prev->next = v->next;
		} else {
			s->versions = v->next;
		}

		if (v->next != NULL) {
			v->next->prev = v->prev;
		}

		s->version_count--;
		unlock_list(s);
	}

	memset(v->data, POISON, v->len);
	rr_ext_group_free(s, v->group);
	v->magic = 0;
	rr_ext_handle_give(s, v);
}

static void version_drop(struct rr_ext_version *v)
{
	if (atomic_fetch_sub_explicit(&v->pins, 1, memory_order_acq_rel) == 1) {
		version_free(v);
	}
}

static rr_ext_cell_t *cell_create(void *host_ctx)
{
	ext_slot_t *s = host_ctx;

	if (!s->cell_mu_ready) {
		return NULL;
	}

	struct rr_ext_cell *c = rr_ext_handle_take(s, sizeof(*c));

	if (c == NULL) {
		return NULL;
	}

	if (rr_mutex_init(&c->mu) != RR_OK) {
		rr_ext_handle_give(s, c);
		return NULL;
	}

	c->slot = s;
	c->magic = CELL_MAGIC;

	if (!lock_list(s)) {
		rr_mutex_destroy(&c->mu);
		rr_ext_handle_give(s, c);
		return NULL;
	}

	c->next = s->cells;

	if (s->cells != NULL) {
		s->cells->prev = c;
	}

	s->cells = c;
	s->cell_count++;
	unlock_list(s);
	return c;
}

/* adopt_len is the bytes to check in the region: a version of 0 bytes still sits in a group. */
static int publish_version(ext_slot_t *s, rr_ext_cell_t *cell, rr_ext_group_t *g, void *data,
                           size_t len, size_t adopt_len, uint32_t file_version, bool absent)
{
	struct rr_ext_cell *c = cell;

	if (c == NULL || c->magic != CELL_MAGIC || c->slot != s) {
		return RR_EXT_CELL_INVALID;
	}

	struct rr_ext_version *v = rr_ext_handle_take(s, sizeof(*v));

	if (v == NULL) {
		return RR_EXT_CELL_NOMEM;
	}

	if (!rr_ext_group_adopt(s, g, data, adopt_len)) {
		rr_ext_handle_give(s, v);
		return RR_EXT_CELL_INVALID;
	}

	v->slot = s;
	v->group = g;
	v->data = data;
	v->len = len;
	v->file_version = file_version;
	v->absent = absent;
	v->current = true;
	v->magic = VERSION_MAGIC;
	atomic_store_explicit(&v->pins, 1, memory_order_relaxed);

	if (!lock_list(s)) {
		rr_ext_group_unadopt(g);
		rr_ext_handle_give(s, v);
		return RR_EXT_CELL_NOMEM;
	}

	v->next = s->versions;

	if (s->versions != NULL) {
		s->versions->prev = v;
	}

	s->versions = v;
	s->version_count++;
	unlock_list(s);

	struct rr_ext_version *old = NULL;

	if (rr_mutex_lock(&c->mu) == RR_OK) {
		old = c->cur;
		c->cur = v;

		if (old != NULL) {
			old->current = false;
		}

		rr_mutex_unlock(&c->mu);
	}

	if (old != NULL) {
		version_drop(old);
	}

	return 0;
}

static int cell_publish(void *host_ctx, rr_ext_cell_t *cell, rr_ext_group_t *g, void *data,
                        size_t len)
{
	return publish_version(host_ctx, cell, g, data, len, len, 0, false);
}

/* Pin the current version. *file_version and *absent may be NULL. NULL for an empty cell. */
static rr_ext_version_t *pin_version(void *host_ctx, rr_ext_cell_t *cell, const void **data,
                                     size_t *len, uint32_t *file_version, bool *absent)
{
	struct rr_ext_cell *c = cell;
	struct rr_ext_version *v = NULL;

	if (c == NULL || c->magic != CELL_MAGIC || c->slot != host_ctx || data == NULL || len == NULL ||
	    rr_mutex_lock(&c->mu) != RR_OK) {
		return NULL;
	}

	v = c->cur;

	if (v != NULL) {
		atomic_fetch_add_explicit(&v->pins, 1, memory_order_relaxed);
		*data = v->data;
		*len = v->len;

		if (file_version != NULL) {
			*file_version = v->file_version;
		}

		if (absent != NULL) {
			*absent = v->absent;
		}
	}

	rr_mutex_unlock(&c->mu);
	return v;
}

static rr_ext_version_t *cell_pin(void *host_ctx, rr_ext_cell_t *cell, const void **data,
                                  size_t *len)
{
	return pin_version(host_ctx, cell, data, len, NULL, NULL);
}

static void cell_destroy(void *host_ctx, rr_ext_cell_t *cell);
static void cell_unpin(void *host_ctx, rr_ext_version_t *version);

rr_ext_cell_t *rr_ext_cell_open(ext_slot_t *s)
{
	return cell_create(s);
}

void rr_ext_cell_close(ext_slot_t *s, rr_ext_cell_t *c)
{
	cell_destroy(s, c);
}

int rr_ext_cell_set(ext_slot_t *s, rr_ext_cell_t *c, const void *data, size_t len,
                    uint32_t file_version, bool absent)
{
	rr_ext_group_t *g = s->host.group_create(s);
	void *p = g != NULL ? s->host.group_alloc(s, g, len != 0 ? len : 1u) : NULL;

	if (p == NULL) {
		s->host.group_destroy(s, g);
		return RR_EXT_CELL_NOMEM;
	}

	if (len != 0) {
		memcpy(p, data, len);
	}

	int rc = publish_version(s, c, g, p, len, len != 0 ? len : 1u, file_version, absent);

	if (rc != 0) {
		s->host.group_destroy(s, g);
	}

	return rc;
}

rr_ext_version_t *rr_ext_cell_get(ext_slot_t *s, rr_ext_cell_t *c, const void **data, size_t *len,
                                  uint32_t *file_version, bool *absent)
{
	return pin_version(s, c, data, len, file_version, absent);
}

void rr_ext_cell_unpin(ext_slot_t *s, rr_ext_version_t *v)
{
	cell_unpin(s, v);
}

static void cell_unpin(void *host_ctx, rr_ext_version_t *version)
{
	struct rr_ext_version *v = version;

	if (v != NULL && v->magic == VERSION_MAGIC && v->slot == host_ctx) {
		version_drop(v);
	}
}

static void cell_unlink(ext_slot_t *s, struct rr_ext_cell *c)
{
	if (c->prev != NULL) {
		c->prev->next = c->next;
	} else {
		s->cells = c->next;
	}

	if (c->next != NULL) {
		c->next->prev = c->prev;
	}

	s->cell_count--;
}

static void cell_close(ext_slot_t *s, struct rr_ext_cell *c)
{
	struct rr_ext_version *old = NULL;

	if (rr_mutex_lock(&c->mu) == RR_OK) {
		old = c->cur;
		c->cur = NULL;
		c->magic = 0;

		if (old != NULL) {
			old->current = false;
		}

		rr_mutex_unlock(&c->mu);
	}

	if (old != NULL) {
		version_drop(old);
	}

	rr_mutex_destroy(&c->mu);
	rr_ext_handle_give(s, c);
}

static void cell_destroy(void *host_ctx, rr_ext_cell_t *cell)
{
	ext_slot_t *s = host_ctx;
	struct rr_ext_cell *c = cell;

	if (c == NULL || c->magic != CELL_MAGIC || c->slot != s || !lock_list(s)) {
		return;
	}

	cell_unlink(s, c);
	unlock_list(s);
	cell_close(s, c);
}

void rr_ext_cell_init(ext_slot_t *slot)
{
	slot->cell_mu_ready = rr_mutex_init(&slot->cell_mu) == RR_OK;
}

void rr_ext_cell_destroy(ext_slot_t *slot)
{
	if (!slot->cell_mu_ready) {
		return;
	}

	size_t pinned = 0;

	for (struct rr_ext_version *v = slot->versions; v != NULL; v = v->next) {
		size_t held = atomic_load_explicit(&v->pins, memory_order_relaxed) - (v->current ? 1u : 0u);

		pinned += held > 0 ? 1u : 0u;
	}

	if (slot->cell_count > 0) {
		RR_LOG_WARN("the extension left %llu cells undestroyed (extension = %s)",
		            (unsigned long long) slot->cell_count, slot->name);
	}

	if (pinned > 0) {
		RR_LOG_WARN("the extension left %llu versions pinned (extension = %s)",
		            (unsigned long long) pinned, slot->name);
	}

	for (struct rr_ext_cell *c = slot->cells; c != NULL; c = c->next) {
		c->cur = NULL;
	}

	while (slot->versions != NULL) {
		version_free(slot->versions);
	}

	while (slot->cells != NULL) {
		struct rr_ext_cell *c = slot->cells;

		cell_unlink(slot, c);
		cell_close(slot, c);
	}

	rr_mutex_destroy(&slot->cell_mu);
	slot->cell_mu_ready = false;
}

void rr_ext_cell_fill(rr_ext_host_t *host)
{
	host->cell_create = cell_create;
	host->cell_publish = cell_publish;
	host->cell_pin = cell_pin;
	host->cell_unpin = cell_unpin;
	host->cell_destroy = cell_destroy;
}
