/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_SYNCED_MARK_H
#define RR_SYNCED_MARK_H

#include <stdint.h>

#include "ratchet/core/status.h"

/*
 * The synced mark of a transaction log: every entry up to synced_index was synced, and every entry
 * up to committed_index (at most synced_index) was also committed. The file holds two slots,
 * written in turn, so a torn write leaves the other one. A slot, little endian: magic (4), version
 * (2), reserved (2, zero), sequence (8), synced index (8), committed index (8), group id (4),
 * CRC32C of the bytes before it (4). The slot with the higher sequence is the current one.
 */

#define RR_SYNCED_MARK_MAGIC 0x4D535252u /* "RRSM" in file order */
#define RR_SYNCED_MARK_VERSION 1u
#define RR_SYNCED_MARK_SLOT_BYTES 40u
#define RR_SYNCED_MARK_SLOTS 2u
#define RR_SYNCED_MARK_FILE_BYTES (RR_SYNCED_MARK_SLOTS * RR_SYNCED_MARK_SLOT_BYTES)

typedef struct rr_synced_mark {
	uint64_t seq; /* from 1; the slot is seq % RR_SYNCED_MARK_SLOTS */
	uint64_t synced_index;
	uint64_t committed_index;
	uint32_t group_id;
} rr_synced_mark_t;

void rr_synced_mark_encode(const rr_synced_mark_t *m, uint8_t out[RR_SYNCED_MARK_SLOT_BYTES]);

/*
 * RR_ERR_CORRUPT for a bad magic, version, reserved field, CRC, a sequence of 0 or a committed
 * index above the synced index.
 */
rr_status_t rr_synced_mark_decode(const uint8_t in[RR_SYNCED_MARK_SLOT_BYTES], rr_synced_mark_t *m);

#endif
