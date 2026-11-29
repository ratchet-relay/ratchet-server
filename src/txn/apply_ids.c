#include <string.h>

#include "core/log.h"
#include "core/mem.h"
#include "txn_apply_internal.h"

static rr_idset_t *window_of(const rr_apply_t *a, uint32_t topic_id)
{
	size_t ti = rr_apply_find_topic(a, topic_id);

	return ti == SIZE_MAX ? NULL : a->topics[ti].ids;
}

/* Give back what the first count messages of the payload reserved. */
static void undo(rr_apply_t *a, rr_txn_reader_t r, uint32_t count, uint64_t owner)
{
	for (uint32_t i = 0; i < count; i++) {
		rr_txn_msg_t m;
		rr_idset_t *ids;

		if (rr_txn_reader_next(&r, &m) != RR_OK) {
			return;
		}

		ids = window_of(a, m.topic_id);

		if (ids != NULL) {
			rr_idset_release(ids, m.rec.idem_key, owner);
		}
	}
}

rr_status_t rr_apply_ids_reserve(rr_apply_t *a, const uint8_t *payload, size_t len,
                                 uint64_t owner, bool *conflict)
{
	rr_txn_reader_t r;

	*conflict = false;

	if (rr_txn_reader_open(payload, len, &r) != RR_OK || r.decision) {
		return RR_ERR_CORRUPT;
	}

	rr_txn_reader_t start = r;

	for (uint32_t i = 0; i < start.msg_count; i++) {
		rr_txn_msg_t m;

		if (rr_txn_reader_next(&r, &m) != RR_OK) {
			undo(a, start, i, owner);
			return RR_ERR_CORRUPT;
		}

		rr_idset_t *ids = window_of(a, m.topic_id);

		if (ids == NULL) {
			continue;
		}

		rr_status_t st = rr_idset_add(ids, m.rec.idem_key, RR_IDSET_SEQ_RESERVED, owner);

		if (st == RR_ERR_EXISTS) {
			*conflict = true;
		}

		if (st != RR_OK) {
			undo(a, start, i, owner);
			return st == RR_ERR_EXISTS ? RR_OK : st;
		}
	}

	return RR_OK;
}

rr_status_t rr_apply_ids_release(rr_apply_t *a, const uint8_t *payload, size_t len,
                                 uint64_t owner)
{
	rr_txn_reader_t r;

	if (rr_txn_reader_open(payload, len, &r) != RR_OK || r.decision) {
		return RR_ERR_CORRUPT;
	}

	undo(a, r, r.msg_count, owner);
	return RR_OK;
}

rr_status_t rr_apply_ids_restore(rr_apply_t *a)
{
	for (size_t i = 0; i < a->prepared_count; i++) {
		const apply_prepared_t *p = &a->prepared[i];
		bool conflict = false;
		rr_status_t st = rr_apply_read_prepare(a, p);

		if (st == RR_OK) {
			st = rr_apply_ids_reserve(a, a->prepare_buf, p->payload_len, p->index, &conflict);
		}

		if (st == RR_OK && conflict) {
			RR_LOG_ERROR("prepared transaction %llu holds a message id that is already taken",
			             (unsigned long long) p->index);
			st = RR_ERR_CORRUPT;
		}

		if (st != RR_OK) {
			return st;
		}
	}

	return RR_OK;
}

rr_status_t rr_apply_result_add(rr_apply_t *a, uint64_t index, uint32_t dropped, bool rejected)
{
	if (dropped == 0 && !rejected) {
		return RR_OK;
	}

	if (a->result_count == APPLY_RESULTS_MAX) {
		memmove(a->results, a->results + 1, (a->result_count - 1) * sizeof(*a->results));
		a->result_count--;
	}

	if (a->result_count == a->result_cap) {
		size_t cap = a->result_cap == 0 ? 16 : a->result_cap * 2;
		apply_result_t *p = rr_realloc(RR_MEM_TXN, a->results, cap * sizeof(*p));

		if (p == NULL) {
			return RR_ERR_NOMEM;
		}

		a->results = p;
		a->result_cap = cap;
	}

	a->results[a->result_count++] = (apply_result_t) {index, dropped, rejected};
	return RR_OK;
}

bool rr_apply_take_result(rr_apply_t *a, uint64_t index, uint32_t *dropped, bool *rejected)
{
	for (size_t i = 0; i < a->result_count; i++) {
		if (a->results[i].index == index) {
			*dropped = a->results[i].dropped;
			*rejected = a->results[i].rejected;
			memmove(&a->results[i], &a->results[i + 1],
			        (a->result_count - i - 1) * sizeof(*a->results));
			a->result_count--;
			return true;
		}
	}

	return false;
}
