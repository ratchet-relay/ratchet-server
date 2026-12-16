/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <string.h>

#include "ratchet/core/mem.h"
#include "ratchet/txn/idset.h"

#define IDSET_CAP_MIN 64u

/* An entry with seq 0 is empty: a topic sequence starts at 1. */
typedef struct entry {
	uint8_t id[RR_IDEM_KEY_BYTES];
	uint64_t seq;
	uint64_t owner;
} entry_t;

struct rr_idset {
	entry_t *tab;
	size_t cap; /* a power of two */
	size_t used;
	uint64_t floor_seq;
};

static size_t hash_id(const uint8_t *id)
{
	uint64_t h = 1469598103934665603ull;

	for (size_t i = 0; i < RR_IDEM_KEY_BYTES; i++) {
		h = (h ^ id[i]) * 1099511628211ull;
	}

	h ^= h >> 32;
	return (size_t) h;
}

static bool live(const rr_idset_t *s, const entry_t *e)
{
	return e->owner != 0 || e->seq >= s->floor_seq;
}

rr_status_t rr_idset_create(rr_idset_t **out)
{
	rr_idset_t *s = RR_NEW(RR_MEM_INDEX, rr_idset_t);

	if (s == NULL) {
		return RR_ERR_NOMEM;
	}

	s->tab = rr_zalloc(RR_MEM_INDEX, IDSET_CAP_MIN, sizeof(*s->tab));

	if (s->tab == NULL) {
		rr_free(s);
		return RR_ERR_NOMEM;
	}

	s->cap = IDSET_CAP_MIN;
	s->floor_seq = 1;
	*out = s;
	return RR_OK;
}

void rr_idset_destroy(rr_idset_t *s)
{
	if (s != NULL) {
		rr_free(s->tab);
		rr_free(s);
	}
}

void rr_idset_set_floor(rr_idset_t *s, uint64_t floor_seq)
{
	if (floor_seq > s->floor_seq) {
		s->floor_seq = floor_seq;
	}
}

/* The slot that holds the id, or the empty slot where it would go. */
static entry_t *probe(const rr_idset_t *s, const uint8_t *id)
{
	size_t mask = s->cap - 1u;
	size_t i = hash_id(id) & mask;

	while (s->tab[i].seq != 0 && memcmp(s->tab[i].id, id, RR_IDEM_KEY_BYTES) != 0) {
		i = (i + 1u) & mask;
	}

	return &s->tab[i];
}

static rr_status_t grow(rr_idset_t *s, size_t cap, bool drop_stale)
{
	entry_t *tab = rr_zalloc(RR_MEM_INDEX, cap, sizeof(*tab));

	if (tab == NULL) {
		return RR_ERR_NOMEM;
	}

	entry_t *old = s->tab;
	size_t old_cap = s->cap;

	s->tab = tab;
	s->cap = cap;
	s->used = 0;

	for (size_t i = 0; i < old_cap; i++) {
		if (old[i].seq != 0 && (!drop_stale || live(s, &old[i]))) {
			*probe(s, old[i].id) = old[i];
			s->used++;
		}
	}

	rr_free(old);
	return RR_OK;
}

rr_status_t rr_idset_add(rr_idset_t *s, const uint8_t *id, uint64_t seq, uint64_t owner)
{
	entry_t *e = probe(s, id);

	if (e->seq != 0) {
		if (live(s, e)) {
			return RR_ERR_EXISTS;
		}

		e->seq = seq;
		e->owner = owner;
		return RR_OK;
	}

	if ((s->used + 1u) * 10u >= s->cap * 7u) {
		rr_status_t st = grow(s, s->cap * 2u, false);

		if (st != RR_OK) {
			return st;
		}

		e = probe(s, id);
	}

	memcpy(e->id, id, RR_IDEM_KEY_BYTES);
	e->seq = seq;
	e->owner = owner;
	s->used++;
	return RR_OK;
}

int rr_idset_find(const rr_idset_t *s, const uint8_t *id, uint64_t *owner)
{
	const entry_t *e = probe(s, id);

	if (e->seq == 0 || !live(s, e)) {
		return 0;
	}

	if (owner != NULL) {
		*owner = e->owner;
	}

	return 1;
}

int rr_idset_find_seq(const rr_idset_t *s, const uint8_t *id, uint64_t *seq, uint64_t *owner)
{
	const entry_t *e = probe(s, id);

	if (e->seq == 0 || !live(s, e)) {
		return 0;
	}

	*seq = e->seq;
	*owner = e->owner;
	return 1;
}

/* Remove a slot and shift the entries behind it back, so no marker of a deletion is needed. */
static void erase(rr_idset_t *s, entry_t *e)
{
	size_t mask = s->cap - 1u;
	size_t hole = (size_t) (e - s->tab);
	size_t i = hole;

	for (;;) {
		i = (i + 1u) & mask;

		if (s->tab[i].seq == 0) {
			break;
		}

		size_t home = hash_id(s->tab[i].id) & mask;

		if (((i - home) & mask) >= ((i - hole) & mask)) {
			s->tab[hole] = s->tab[i];
			hole = i;
		}
	}

	memset(&s->tab[hole], 0, sizeof(s->tab[hole]));
	s->used--;
}

int rr_idset_release(rr_idset_t *s, const uint8_t *id, uint64_t owner)
{
	entry_t *e = probe(s, id);

	if (e->seq == 0 || e->owner != owner || owner == 0) {
		return 0;
	}

	erase(s, e);
	return 1;
}

rr_status_t rr_idset_prune(rr_idset_t *s)
{
	size_t stale = 0;

	for (size_t i = 0; i < s->cap; i++) {
		stale += s->tab[i].seq != 0 && !live(s, &s->tab[i]) ? 1u : 0u;
	}

	if (stale == 0) {
		return RR_OK;
	}

	size_t cap = IDSET_CAP_MIN;

	while ((s->used - stale + 1u) * 10u >= cap * 7u) {
		cap *= 2u;
	}

	return grow(s, cap, true);
}

size_t rr_idset_count(const rr_idset_t *s)
{
	return s->used;
}

rr_status_t rr_idset_split(const rr_idset_t *s, uint64_t below, rr_idindex_entry_t **out,
                           size_t *n_below, size_t *n_rest)
{
	*out = NULL;
	*n_below = 0;
	*n_rest = 0;

	if (s->used == 0) {
		return RR_OK;
	}

	rr_idindex_entry_t *list = rr_alloc(RR_MEM_INDEX, s->used * sizeof(*list));

	if (list == NULL) {
		return RR_ERR_NOMEM;
	}

	size_t lo = 0;
	size_t hi = s->used;

	for (size_t i = 0; i < s->cap; i++) {
		const entry_t *e = &s->tab[i];

		if (e->seq == 0 || e->owner != 0 || !live(s, e)) {
			continue;
		}

		rr_idindex_entry_t *to = e->seq < below ? &list[lo++] : &list[--hi];

		memcpy(to->id, e->id, RR_IDEM_KEY_BYTES);
		to->seq = e->seq;
	}

	size_t rest = s->used - hi;

	if (lo + rest == 0) {
		rr_free(list);
		return RR_OK;
	}

	memmove(&list[lo], &list[hi], rest * sizeof(*list));
	*out = list;
	*n_below = lo;
	*n_rest = rest;
	return RR_OK;
}
