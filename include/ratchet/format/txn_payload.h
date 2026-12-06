/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_TXN_PAYLOAD_H
#define RR_TXN_PAYLOAD_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/format/principal_hash.h"
#include "ratchet/format/record.h"

/*
 * The payload of a PREPARE, COMMIT or ABORT log entry, little endian. Fixed part (32 bytes):
 * version (1), flags (1, zero), reserved (2, zero), message count (4), producer id (8),
 * transaction sequence (8), commit time in microseconds (8). Then each message: topic id (4) and
 * one record (format/record.h). The deltas of a staged record are zero: the apply step assigns
 * offset, sequence and time. A decision entry for a prepared transaction has no messages.
 */

/*
 * Flags (bit set in the flags byte). DECISION: a COMMIT or ABORT entry for a prepared transaction.
 * It has no messages and 8 more bytes after the fixed part: the log index of the PREPARE entry,
 * which is the transaction id. OWNER: a PREPARE entry has the owner between the fixed part
 * and the messages: the 32-byte principal hash of the preparing client (rr_principal_hash). Both
 * flags together are invalid.
 */
#define RR_TXN_FLAG_DECISION 1u
#define RR_TXN_FLAG_OWNER 2u
#define RR_TXN_DECISION_BYTES 40u

#define RR_TXN_PAYLOAD_VERSION 1u
#define RR_TXN_PAYLOAD_FIXED_BYTES 32u
#define RR_TXN_MSG_PREFIX_BYTES 4u
/* Smallest encoded message: topic id, fixed record part, empty header block, two lengths. */
#define RR_TXN_MSG_MIN_BYTES (RR_TXN_MSG_PREFIX_BYTES + RR_RECORD_FIXED_BYTES + 2u + 8u)

typedef struct rr_txn_msg {
	uint32_t topic_id;
	rr_record_t rec;
} rr_txn_msg_t;

typedef struct rr_txn_payload {
	uint64_t producer_id;
	uint64_t txn_seq;
	uint64_t commit_ts_us;
	const rr_txn_msg_t *msgs;
	uint32_t msg_count;
} rr_txn_payload_t;

/* Writes the fixed part, RR_TXN_PAYLOAD_FIXED_BYTES bytes. The messages follow it. */
void rr_txn_payload_head_encode(uint8_t *out, uint32_t msg_count, uint64_t producer_id,
                                uint64_t txn_seq, uint64_t commit_ts_us);

/* Writes a decision payload, RR_TXN_DECISION_BYTES bytes. */
void rr_txn_decision_encode(uint8_t *out, uint64_t producer_id, uint64_t txn_seq,
                            uint64_t commit_ts_us, uint64_t prepare_index);

/*
 * Writes the head of a PREPARE payload: the fixed part, then the owner hash. The messages follow.
 * Returns the head size, RR_TXN_PAYLOAD_FIXED_BYTES + RR_PRINCIPAL_HASH_BYTES.
 */
size_t rr_txn_prepare_head_encode(uint8_t *out, uint32_t msg_count, uint64_t producer_id,
                                  uint64_t txn_seq, uint64_t commit_ts_us,
                                  const uint8_t owner[RR_PRINCIPAL_HASH_BYTES]);

/* Encoded size. RR_ERR_INVALID for a bad message, a record delta or a size above the entry maximum.
 */
rr_status_t rr_txn_payload_size(const rr_txn_payload_t *p, size_t *out);
rr_status_t rr_txn_payload_encode(const rr_txn_payload_t *p, uint8_t *out, size_t cap, size_t *len);

/* Reads a payload in place. Decoded pointers point into the input buffer. */
typedef struct rr_txn_reader {
	uint64_t producer_id;
	uint64_t txn_seq;
	uint64_t commit_ts_us;
	uint32_t msg_count;
	int decision;           /* nonzero for a decision payload */
	uint64_t prepare_index; /* the transaction id, set for a decision */
	const uint8_t *owner;   /* RR_PRINCIPAL_HASH_BYTES bytes, NULL when the payload has none */
	const uint8_t *in;
	size_t avail;
	size_t pos;
	uint32_t next_idx;
} rr_txn_reader_t;

/* Checks the fixed part and that the count fits the length. RR_ERR_CORRUPT on any violation. */
rr_status_t rr_txn_reader_open(const uint8_t *in, size_t avail, rr_txn_reader_t *r);

/* Call at most msg_count times. RR_ERR_CORRUPT for a bad record or a nonzero delta. */
rr_status_t rr_txn_reader_next(rr_txn_reader_t *r, rr_txn_msg_t *m);

/* RR_ERR_CORRUPT unless every message was read and no bytes remain. */
rr_status_t rr_txn_reader_finish(const rr_txn_reader_t *r);

#endif
