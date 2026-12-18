/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RRC_CLIENT_LIST_INTERNAL_H
#define RRC_CLIENT_LIST_INTERNAL_H

#include <stddef.h>

#include "ratchet/client/rr_client.h"

/*
 * A list is one allocation: its head, then count elements, then a tail that holds what the
 * elements point to (strings, string arrays, member rows) in element order. The block moves while
 * it grows, so pointers into it are set once, by a walk over the tail in the same order.
 */
typedef struct rrci_block {
	unsigned char *base;
	size_t len;
	size_t cap;
} rrci_block_t;

/* The offset of the first element after a head of head_bytes. */
size_t rrci_list_items_offset(size_t head_bytes);

/* Allocate the head and count zeroed elements of elem_bytes. */
rrc_status_t rrci_list_begin(rrci_block_t *b, size_t head_bytes, size_t count, size_t elem_bytes);

/* Append n zeroed bytes to the tail at an alignment of a pointer; *off is where they start. */
rrc_status_t rrci_list_put(rrci_block_t *b, size_t n, size_t *off);

/* Append a string of at most max bytes before its NUL; RRC_ERR_PROTOCOL when it has none. */
rrc_status_t rrci_list_put_str(rrci_block_t *b, const char *s, size_t max);

/* Give the block back at its used size; *b is empty after. */
unsigned char *rrci_list_end(rrci_block_t *b);

void rrci_list_drop(rrci_block_t *b);

/* A walk over the tail of a finished block, in the order it was written. */
typedef struct rrci_walk {
	unsigned char *base;
	size_t off;
} rrci_walk_t;

void *rrci_walk_take(rrci_walk_t *w, size_t n);
const char *rrci_walk_str(rrci_walk_t *w);

#endif
