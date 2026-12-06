/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"
#include "server_txn_internal.h"

#define IDS_MIN_CAP 64u

static bool is_empty(const uint8_t *slot)
{
	static const uint8_t zero[RR_IDEM_KEY_BYTES] = {0};

	return memcmp(slot, zero, RR_IDEM_KEY_BYTES) == 0;
}

static size_t slot_of(const uint8_t key[RR_IDEM_KEY_BYTES], size_t cap)
{
	uint64_t h = rr_get_le64(key) ^ (rr_get_le64(key + 8) * 0x9E3779B97F4A7C15ull);

	return (size_t) (h ^ (h >> 32)) & (cap - 1u);
}

/* Returns the slot of the key, or the empty slot where it belongs. The table is never full. */
static size_t probe(const uint8_t *keys, size_t cap, const uint8_t key[RR_IDEM_KEY_BYTES])
{
	size_t i = slot_of(key, cap);

	while (!is_empty(keys + i * RR_IDEM_KEY_BYTES) &&
	       memcmp(keys + i * RR_IDEM_KEY_BYTES, key, RR_IDEM_KEY_BYTES) != 0) {
		i = (i + 1u) & (cap - 1u);
	}

	return i;
}

static rr_status_t grow(txn_ids_t *t)
{
	size_t cap = t->cap == 0 ? IDS_MIN_CAP : t->cap * 2u;
	uint8_t *keys = rr_zalloc(RR_MEM_TXN, cap, RR_IDEM_KEY_BYTES);

	if (keys == NULL) {
		return RR_ERR_NOMEM;
	}

	for (size_t i = 0; i < t->cap; i++) {
		const uint8_t *old = t->keys + i * RR_IDEM_KEY_BYTES;

		if (!is_empty(old)) {
			memcpy(keys + probe(keys, cap, old) * RR_IDEM_KEY_BYTES, old, RR_IDEM_KEY_BYTES);
		}
	}

	rr_free(t->keys);
	t->keys = keys;
	t->cap = cap;
	return RR_OK;
}

rr_status_t txn_ids_add(txn_ids_t *t, const uint8_t key[RR_IDEM_KEY_BYTES])
{
	if (t->cap == 0 || (t->count + 1u) * 2u > t->cap) {
		rr_status_t st = grow(t);

		if (st != RR_OK) {
			return st;
		}
	}

	size_t i = probe(t->keys, t->cap, key);

	if (!is_empty(t->keys + i * RR_IDEM_KEY_BYTES)) {
		return RR_ERR_EXISTS;
	}

	memcpy(t->keys + i * RR_IDEM_KEY_BYTES, key, RR_IDEM_KEY_BYTES);
	t->count++;
	return RR_OK;
}

void txn_ids_free(txn_ids_t *t)
{
	rr_free(t->keys);
	memset(t, 0, sizeof(*t));
}
