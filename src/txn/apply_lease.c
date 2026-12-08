/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/log.h"
#include "ratchet/format/lease.h"
#include "txn_apply_internal.h"

const rr_lease_table_t *rr_apply_leases(const rr_apply_t *a)
{
	return a->leases;
}

uint64_t rr_apply_lease_epoch(const rr_apply_t *a)
{
	return a->lease_epoch;
}

rr_status_t rr_apply_lease_load(rr_apply_t *a, const rr_lease_t *rows, size_t count)
{
	return rr_lease_table_load(a->leases, rows, count);
}

static rr_status_t assign_row(rr_apply_t *a, const rr_lease_row_t *row)
{
	const rr_lease_t *old = rr_lease_table_find(a->leases, row->topic_id, row->name);

	/* The owner that is named is the owner already: nothing to move, nothing to fence. */
	if (old != NULL && old->owner_node == row->owner_node &&
	    old->owner_session == row->owner_session) {
		return RR_OK;
	}

	if (row->fence) {
		rr_status_t st =
		    rr_cursor_table_bump(a->cursors, row->topic_id, row->name, row->expected_generation);

		if (st != RR_OK) {
			return st;
		}
	}

	return rr_lease_table_assign(a->leases, row->topic_id, row->name, row->owner_node,
	                             row->owner_session);
}

static rr_status_t release_row(rr_apply_t *a, const rr_lease_row_t *row)
{
	const rr_lease_t *old = rr_lease_table_find(a->leases, row->topic_id, row->name);

	/* Only a release that will clear the role may fence: another owner keeps its generation. */
	if (row->fence && old != NULL && old->owner_node == row->owner_node &&
	    old->owner_session == row->owner_session) {
		rr_status_t st =
		    rr_cursor_table_bump(a->cursors, row->topic_id, row->name, row->expected_generation);

		if (st != RR_OK) {
			return st;
		}
	}

	return rr_lease_table_release(a->leases, row->topic_id, row->name, row->owner_node,
	                              row->owner_session);
}

static rr_status_t apply_row(rr_apply_t *a, uint8_t op, const rr_lease_row_t *row)
{
	if (rr_apply_find_topic(a, row->topic_id) == SIZE_MAX) {
		return RR_ERR_NOT_FOUND;
	}

	return op == RR_LEASE_OP_ASSIGN ? assign_row(a, row) : release_row(a, row);
}

rr_status_t rr_apply_lease_entry(rr_apply_t *a, const rr_txlog_entry_t *e)
{
	rr_lease_reader_t r;

	a->lease_epoch++;

	if (rr_lease_reader_open(e->payload, e->payload_len, &r) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	/* Read every row first: a bad row must not leave half an entry applied. */
	rr_lease_reader_t scan = r;
	rr_lease_row_t row;

	for (uint32_t i = 0; i < scan.count; i++) {
		if (rr_lease_reader_next(&scan, &row) != RR_OK) {
			return RR_ERR_CORRUPT;
		}
	}

	if (rr_lease_reader_finish(&scan) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	for (uint32_t i = 0; i < r.count; i++) {
		if (rr_lease_reader_next(&r, &row) != RR_OK) {
			return RR_ERR_CORRUPT;
		}

		rr_status_t st = apply_row(a, r.op, &row);

		if (st == RR_ERR_NOMEM) {
			return st;
		}

		/* A race (another generation, a lease that moved) is routine: the node sends again. */
		if (st != RR_OK && st != RR_ERR_CONFLICT && st != RR_ERR_NOT_FOUND) {
			RR_LOG_WARN("lease row at log index %llu was not applied, status %d (topic_id = %u)",
			            (unsigned long long) e->index, (int) st, (unsigned) row.topic_id);
		} else if (st == RR_ERR_NOT_FOUND && r.op == RR_LEASE_OP_ASSIGN) {
			RR_LOG_WARN("lease row at log index %llu names an unknown topic (topic_id = %u)",
			            (unsigned long long) e->index, (unsigned) row.topic_id);
		}
	}

	return RR_OK;
}
