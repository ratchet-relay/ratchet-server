/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/log.h"
#include "ratchet/format/cursor.h"
#include "txn_apply_internal.h"

const rr_cursor_table_t *rr_apply_cursors(const rr_apply_t *a)
{
	return a->cursors;
}

rr_status_t rr_apply_cursor_load(rr_apply_t *a, const rr_cursor_t *rows, size_t count)
{
	return rr_cursor_table_load(a->cursors, rows, count);
}

uint64_t rr_apply_cursor_result(const rr_apply_t *a, rr_status_t *status)
{
	*status = a->cursor_result;
	return a->cursor_result_index;
}

/* A cursor value is a topic sequence that was assigned: 0, or below the next sequence. */
static rr_status_t check_row(const rr_apply_t *a, const rr_cursor_row_t *row)
{
	size_t ti = rr_apply_find_topic(a, row->topic_id);

	if (ti == SIZE_MAX) {
		return RR_ERR_NOT_FOUND;
	}

	return row->value < a->topics[ti].next_seq ? RR_OK : RR_ERR_INVALID;
}

static rr_status_t apply_row(rr_apply_t *a, uint8_t op, const rr_cursor_row_t *row)
{
	rr_status_t st = check_row(a, row);

	if (st != RR_OK) {
		return st;
	}

	if (op == RR_CURSOR_OP_SET) {
		return rr_cursor_table_set(a->cursors, row->topic_id, row->name, row->expected_generation,
		                           row->value);
	}

	return rr_cursor_table_update(a->cursors, row->topic_id, row->name, row->generation,
	                              row->value);
}

rr_status_t rr_apply_cursor_entry(rr_apply_t *a, const rr_txlog_entry_t *e)
{
	rr_cursor_reader_t r;

	if (rr_cursor_reader_open(e->payload, e->payload_len, &r) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	/* Read every row first: a bad row must not leave half an entry applied. */
	rr_cursor_reader_t scan = r;
	rr_cursor_row_t row;

	for (uint32_t i = 0; i < scan.count; i++) {
		if (rr_cursor_reader_next(&scan, &row) != RR_OK) {
			return RR_ERR_CORRUPT;
		}
	}

	if (rr_cursor_reader_finish(&scan) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	for (uint32_t i = 0; i < r.count; i++) {
		if (rr_cursor_reader_next(&r, &row) != RR_OK) {
			return RR_ERR_CORRUPT;
		}

		rr_status_t st = apply_row(a, r.op, &row);

		if (st == RR_ERR_NOMEM) {
			return st;
		}

		if (r.op == RR_CURSOR_OP_SET) {
			a->cursor_result_index = e->index;
			a->cursor_result = st;
		}

		if (st != RR_OK && st != RR_ERR_CONFLICT) {
			RR_LOG_WARN("cursor row at log index %llu was not applied, status %d (topic_id = %u)",
			            (unsigned long long) e->index, (int) st, (unsigned) row.topic_id);
		} else if (st == RR_ERR_CONFLICT && r.op == RR_CURSOR_OP_SET) {
			RR_LOG_WARN("SEEK at log index %llu found another generation (topic_id = %u)",
			            (unsigned long long) e->index, (unsigned) row.topic_id);
		}
	}

	return RR_OK;
}
