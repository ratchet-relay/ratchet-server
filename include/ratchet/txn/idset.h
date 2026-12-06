/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_IDSET_H
#define RR_IDSET_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/format/record.h"
#include "ratchet/storage/idindex.h"

/*
 * The message ids of one topic that are in the duplicate window, held in memory. Each entry has the
 * id, the topic sequence of the message and an owner. Owner 0 is a committed message. A non-zero
 * owner is a prepared transaction that reserved the id (its PREPARE log index): the id is taken
 * but the message is not visible yet.
 *
 * The window is the messages at or above the floor, a topic sequence. An entry below the floor
 * with owner 0 is not in the set, whatever the table still holds: the answer depends only on the
 * log, never on when the memory was freed.
 *
 * Owner: the apply thread. One thread uses a set.
 */
typedef struct rr_idset rr_idset_t;

#define RR_IDSET_SEQ_RESERVED UINT64_MAX

rr_status_t rr_idset_create(rr_idset_t **out);
void rr_idset_destroy(rr_idset_t *s);

/* Messages below the floor are out of the window. The floor never goes down. */
void rr_idset_set_floor(rr_idset_t *s, uint64_t floor_seq);

/* RR_ERR_EXISTS when the id is in the window (the set is unchanged), RR_ERR_NOMEM on the limit. */
rr_status_t rr_idset_add(rr_idset_t *s, const uint8_t *id, uint64_t seq, uint64_t owner);

/* 1 and the owner when the id is in the window, else 0. owner may be NULL. */
int rr_idset_find(const rr_idset_t *s, const uint8_t *id, uint64_t *owner);

/* A reserved id of owner becomes a message with this sequence. RR_ERR_NOT_FOUND when it is not. */
rr_status_t rr_idset_settle(rr_idset_t *s, const uint8_t *id, uint64_t owner, uint64_t seq);

/* Remove the id when it is reserved by owner. Returns 1 when removed. */
int rr_idset_release(rr_idset_t *s, const uint8_t *id, uint64_t owner);

/*
 * Copy the committed entries (owner 0, in the window) that pick accepts into a new array, for
 * writing an index file. *out is NULL when none. The caller frees it with rr_free.
 */
rr_status_t rr_idset_collect(const rr_idset_t *s,
                             int (*pick)(const uint8_t *id, uint64_t seq, void *ctx), void *ctx,
                             rr_idindex_entry_t **out, size_t *n);

/* Remove the committed entry of the id, if there is one. */
void rr_idset_forget(rr_idset_t *s, const uint8_t *id);

/* Drop the entries below the floor to give the memory back. */
rr_status_t rr_idset_prune(rr_idset_t *s);

/* Entries held, stale ones included. */
size_t rr_idset_count(const rr_idset_t *s);

#endif
