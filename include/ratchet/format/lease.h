/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_LEASE_H
#define RR_LEASE_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/core/topic_name.h"

/*
 * The payload of a LEASE log entry, little endian: version (1), operation (1), reserved (2, zero),
 * row count (4), then each row: topic id (4), expected generation (4), owner node (4), name length
 * (1), flags (1), reserved (2, zero), owner session (8), name bytes. A subscription is a topic id
 * and a name. ASSIGN gives the active role to a node and its connection (the session), replacing
 * any owner. Flag 1 (fence) is for an owner that did not leave: the cursor table must hold the
 * expected generation and the apply step bumps it, so the old owner's acks are dropped. Without the
 * flag the expected generation is 0 and the generation does not change. RELEASE clears the role
 * when the owner is still the one named. Its expected generation is 0 and it has no flags.
 */

#define RR_LEASE_PAYLOAD_VERSION 1u
#define RR_LEASE_OP_ASSIGN 1u
#define RR_LEASE_OP_RELEASE 2u

#define RR_LEASE_HEAD_BYTES 8u
#define RR_LEASE_ROW_FIXED_BYTES 24u
#define RR_LEASE_NAME_MAX (RR_TOPIC_NAME_MAX - 1)

/* Most rows in one entry. */
#define RR_LEASE_ROWS_PER_ENTRY_MAX 1024u
#define RR_LEASE_PAYLOAD_MAX_BYTES                                                                 \
	(RR_LEASE_HEAD_BYTES +                                                                         \
	 RR_LEASE_ROWS_PER_ENTRY_MAX * (RR_LEASE_ROW_FIXED_BYTES + RR_LEASE_NAME_MAX))

typedef struct rr_lease_row {
	uint32_t topic_id;
	uint32_t expected_generation;
	uint32_t owner_node; /* a node id, 1 to 2147483647 */
	uint64_t owner_session;
	uint8_t fence; /* 0 or 1: an ASSIGN that bumps the generation */
	char name[RR_TOPIC_NAME_MAX];
} rr_lease_row_t;

/* Walks the rows of a payload. */
typedef struct rr_lease_reader {
	const uint8_t *in;
	size_t len;
	size_t pos;
	uint8_t op;
	uint32_t count;
	uint32_t left;
} rr_lease_reader_t;

/* out has RR_LEASE_HEAD_BYTES. RR_ERR_INVALID for a bad operation or a count of 0 or too big. */
rr_status_t rr_lease_head_encode(uint8_t op, uint32_t count, uint8_t *out);

/*
 * Appends one row at out. RR_ERR_INVALID for a bad name, a topic id, node or session of 0, a row
 * that does not fit in cap, or a generation or fence rule that the operation breaks.
 */
rr_status_t rr_lease_row_encode(uint8_t op, const rr_lease_row_t *r, uint8_t *out, size_t cap,
                                size_t *len);

/* RR_ERR_CORRUPT for a bad version, operation, reserved byte or count. */
rr_status_t rr_lease_reader_open(const uint8_t *in, size_t len, rr_lease_reader_t *r);

/* Call count times. RR_ERR_CORRUPT for any violation in the row. */
rr_status_t rr_lease_reader_next(rr_lease_reader_t *r, rr_lease_row_t *out);

/* RR_ERR_CORRUPT unless every row was read and no bytes remain. */
rr_status_t rr_lease_reader_finish(const rr_lease_reader_t *r);

#endif
