/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_SERVER_TXN_INTERNAL_H
#define RR_SERVER_TXN_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/format/record.h"

/*
 * The message ids of one open transaction, in an open-addressing table of 16-byte keys. A zero key
 * is not a valid id, so an all-zero slot is empty. Raft thread only.
 */
typedef struct txn_ids {
	uint8_t *keys; /* cap slots of RR_IDEM_KEY_BYTES */
	size_t cap;    /* zero, or a power of two */
	size_t count;
} txn_ids_t;

/* RR_OK when added, RR_ERR_EXISTS when the key is already in, RR_ERR_NOMEM when the table cannot
 * grow. */
rr_status_t txn_ids_add(txn_ids_t *t, const uint8_t key[RR_IDEM_KEY_BYTES]);

void txn_ids_free(txn_ids_t *t);

#endif
