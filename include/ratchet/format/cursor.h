/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_CURSOR_H
#define RR_CURSOR_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/core/topic_name.h"

/*
 * The payload of a CURSOR log entry, little endian: version (1), operation (1), reserved (2, zero),
 * row count (4), then each row: topic id (4), generation (4), expected generation (4), value (8),
 * name length (1), reserved (3, zero), name bytes. A subscription is a topic id and a name.
 * UPDATE rows carry the latest acked sequence of a generation and have an expected generation of 0.
 * A SET is one row from a SEEK: it needs the table to hold the expected generation and sets the
 * next one, so its generation is the expected generation plus 1.
 */

#define RR_CURSOR_PAYLOAD_VERSION 1u
#define RR_CURSOR_OP_UPDATE 1u
#define RR_CURSOR_OP_SET 2u

#define RR_CURSOR_HEAD_BYTES 8u
#define RR_CURSOR_ROW_FIXED_BYTES 24u
#define RR_CURSOR_NAME_MAX (RR_TOPIC_NAME_MAX - 1)

/* Most rows in one entry. */
#define RR_CURSOR_ROWS_PER_ENTRY_MAX 4096u
#define RR_CURSOR_PAYLOAD_MAX_BYTES                                                                \
	(RR_CURSOR_HEAD_BYTES +                                                                        \
	 RR_CURSOR_ROWS_PER_ENTRY_MAX * (RR_CURSOR_ROW_FIXED_BYTES + RR_CURSOR_NAME_MAX))

typedef struct rr_cursor_row {
	uint32_t topic_id;
	uint32_t generation;
	uint32_t expected_generation;
	uint64_t value;
	char name[RR_TOPIC_NAME_MAX];
} rr_cursor_row_t;

/* Walks the rows of a payload. */
typedef struct rr_cursor_reader {
	const uint8_t *in;
	size_t len;
	size_t pos;
	uint8_t op;
	uint32_t count;
	uint32_t left;
} rr_cursor_reader_t;

/* out has RR_CURSOR_HEAD_BYTES. RR_ERR_INVALID for a bad operation or a count of 0 or too big. */
rr_status_t rr_cursor_head_encode(uint8_t op, uint32_t count, uint8_t *out);

/*
 * Appends one row at out. RR_ERR_INVALID for a bad name, a topic id of 0, a row that does not fit
 * in cap, or a generation rule that the operation breaks.
 */
rr_status_t rr_cursor_row_encode(uint8_t op, const rr_cursor_row_t *r, uint8_t *out, size_t cap,
                                 size_t *len);

/*
 * RR_ERR_CORRUPT for a bad version, operation, reserved byte or count, or a SET with more than one
 * row.
 */
rr_status_t rr_cursor_reader_open(const uint8_t *in, size_t len, rr_cursor_reader_t *r);

/* Call count times. RR_ERR_CORRUPT for any violation in the row. */
rr_status_t rr_cursor_reader_next(rr_cursor_reader_t *r, rr_cursor_row_t *out);

/* RR_ERR_CORRUPT unless every row was read and no bytes remain. */
rr_status_t rr_cursor_reader_finish(const rr_cursor_reader_t *r);

#endif
