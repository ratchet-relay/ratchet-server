/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "client_list_internal.h"
#include "ratchet/core/mem.h"

#define LIST_ALIGN _Alignof(max_align_t)

static size_t align_up(size_t n)
{
	return (n + LIST_ALIGN - 1u) & ~(LIST_ALIGN - 1u);
}

size_t rrci_list_items_offset(size_t head_bytes)
{
	return align_up(head_bytes);
}

static rrc_status_t grow(rrci_block_t *b, size_t need)
{
	if (need <= b->cap) {
		return RRC_OK;
	}

	size_t cap = b->cap * 2 > need ? b->cap * 2 : need;
	unsigned char *p = rr_realloc(RR_MEM_CLIENT, b->base, cap);

	if (p == NULL) {
		return RRC_ERR_NOMEM;
	}

	b->base = p;
	b->cap = cap;
	return RRC_OK;
}

rrc_status_t rrci_list_begin(rrci_block_t *b, size_t head_bytes, size_t count, size_t elem_bytes)
{
	size_t items = rrci_list_items_offset(head_bytes);

	b->base = NULL;
	b->len = 0;
	b->cap = 0;

	if (count > (SIZE_MAX - items) / elem_bytes) {
		return RRC_ERR_NOMEM;
	}

	size_t len = items + count * elem_bytes;

	b->base = rr_zalloc(RR_MEM_CLIENT, 1, len);

	if (b->base == NULL) {
		return RRC_ERR_NOMEM;
	}

	b->len = len;
	b->cap = len;
	return RRC_OK;
}

rrc_status_t rrci_list_put(rrci_block_t *b, size_t n, size_t *off)
{
	size_t at = (b->len + _Alignof(void *) - 1u) & ~(_Alignof(void *) - 1u);
	rrc_status_t rc = grow(b, at + n);

	if (rc != RRC_OK) {
		return rc;
	}

	memset(b->base + b->len, 0, at + n - b->len);
	b->len = at + n;
	*off = at;
	return RRC_OK;
}

rrc_status_t rrci_list_put_str(rrci_block_t *b, const char *s, size_t max)
{
	const char *end = memchr(s, '\0', max + 1u);

	if (end == NULL) {
		return RRC_ERR_PROTOCOL;
	}

	size_t n = (size_t) (end - s) + 1u;
	rrc_status_t rc = grow(b, b->len + n);

	if (rc != RRC_OK) {
		return rc;
	}

	memcpy(b->base + b->len, s, n);
	b->len += n;
	return RRC_OK;
}

unsigned char *rrci_list_end(rrci_block_t *b)
{
	unsigned char *p = b->base;

	if (b->len < b->cap) {
		unsigned char *fit = rr_realloc(RR_MEM_CLIENT, p, b->len);

		p = fit != NULL ? fit : p;
	}

	b->base = NULL;
	b->len = 0;
	b->cap = 0;
	return p;
}

void rrci_list_drop(rrci_block_t *b)
{
	rr_free(b->base);
	b->base = NULL;
	b->len = 0;
	b->cap = 0;
}

void *rrci_walk_take(rrci_walk_t *w, size_t n)
{
	w->off = (w->off + _Alignof(void *) - 1u) & ~(_Alignof(void *) - 1u);

	void *p = w->base + w->off;

	w->off += n;
	return p;
}

const char *rrci_walk_str(rrci_walk_t *w)
{
	const char *s = (const char *) (w->base + w->off);

	w->off += strlen(s) + 1u;
	return s;
}
