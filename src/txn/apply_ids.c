/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/partition.h"
#include "txn_apply_internal.h"

static apply_topic_t *topic_of(const rr_apply_t *a, uint32_t topic_id)
{
	size_t ti = rr_apply_find_topic(a, topic_id);

	return ti == SIZE_MAX ? NULL : &a->topics[ti];
}

static rr_idset_t *reserved_of(const rr_apply_t *a, uint32_t topic_id)
{
	const apply_topic_t *t = topic_of(a, topic_id);

	return t == NULL ? NULL : t->reserved;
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

		ids = reserved_of(a, m.topic_id);

		if (ids != NULL) {
			rr_idset_release(ids, m.rec.idem_key, owner);
		}
	}
}

rr_status_t rr_apply_ids_reserve(rr_apply_t *a, const uint8_t *payload, size_t len, uint64_t owner,
                                 bool *conflict)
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

		apply_topic_t *t = topic_of(a, m.topic_id);

		if (t == NULL) {
			continue;
		}

		bool taken = false;
		uint64_t holder = 0;
		uint32_t part = rr_partition_for(m.rec.idem_key, t->part_count);
		rr_status_t st = rr_apply_id_probe(t, part, m.rec.idem_key, &taken, &holder);

		if (st == RR_OK && !taken && t->reserved == NULL) {
			st = rr_idset_create(&t->reserved);
		}

		if (st == RR_OK && !taken) {
			st = rr_idset_add(t->reserved, m.rec.idem_key, RR_IDSET_SEQ_RESERVED, owner);
		} else if (st == RR_OK) {
			*conflict = true;
			st = RR_ERR_EXISTS;
		}

		if (st != RR_OK) {
			undo(a, start, i, owner);
			return st == RR_ERR_EXISTS ? RR_OK : st;
		}
	}

	return RR_OK;
}

rr_status_t rr_apply_ids_release(rr_apply_t *a, const uint8_t *payload, size_t len, uint64_t owner)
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

rr_status_t rr_apply_result_add(rr_apply_t *a, uint64_t index, uint32_t dropped, bool rejected,
                                uint64_t repeat_of)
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

	a->results[a->result_count++] = (apply_result_t) {index, dropped, rejected, repeat_of};
	return RR_OK;
}

static bool take_result(rr_apply_t *a, uint64_t index, apply_result_t *out)
{
	for (size_t i = 0; i < a->result_count; i++) {
		if (a->results[i].index == index) {
			*out = a->results[i];
			memmove(&a->results[i], &a->results[i + 1],
			        (a->result_count - i - 1) * sizeof(*a->results));
			a->result_count--;
			return true;
		}
	}

	return false;
}

bool rr_apply_take_result(rr_apply_t *a, uint64_t index, uint32_t *dropped, bool *rejected)
{
	apply_result_t r;

	if (!take_result(a, index, &r)) {
		return false;
	}

	*dropped = r.dropped;
	*rejected = r.rejected;
	return true;
}

rr_status_t rr_apply_take_prepare(rr_apply_t *a, uint64_t index, uint64_t *txn)
{
	apply_result_t r;

	*txn = index;

	if (!take_result(a, index, &r) || !r.rejected) {
		return RR_OK;
	}

	if (r.repeat_of == 0) {
		return RR_ERR_CONFLICT;
	}

	*txn = r.repeat_of;
	return RR_OK;
}

bool rr_apply_prepared_match(const rr_apply_t *a, const uint8_t owner[RR_PRINCIPAL_HASH_BYTES],
                             const uint8_t *msgs, size_t len, uint32_t count, uint64_t *txn)
{
	rr_prepared_info_t info;
	uint64_t first = 0;
	size_t pos = 0;

	for (uint32_t i = 0; i < count; i++) {
		rr_record_t rec;
		size_t used = 0;
		uint64_t holder = 0;

		if (len - pos < RR_TXN_MSG_PREFIX_BYTES) {
			return false;
		}

		const rr_idset_t *ids = reserved_of(a, rr_get_le32(msgs + pos));

		pos += RR_TXN_MSG_PREFIX_BYTES;

		if (ids == NULL || rr_record_decode(msgs + pos, len - pos, &rec, &used) != RR_OK) {
			return false;
		}

		pos += used;

		if (rr_idset_find(ids, rec.idem_key, &holder) == 0 || holder == 0) {
			return false;
		}

		if (i == 0) {
			first = holder;
		} else if (holder != first) {
			return false;
		}
	}

	if (rr_apply_prepared_find(a, first, &info) != RR_OK || info.msg_count != count ||
	    memcmp(info.owner, owner, RR_PRINCIPAL_HASH_BYTES) != 0) {
		return false;
	}

	*txn = first;
	return true;
}

rr_status_t rr_apply_id_probe(const apply_topic_t *t, uint32_t part, const uint8_t *id, bool *taken,
                              uint64_t *owner)
{
	uint64_t floor_seq = atomic_load_explicit(&t->marks->first, memory_order_relaxed);
	const rr_idset_t *ids = t->parts[part].ids;
	uint64_t held = 0;

	*taken = false;
	*owner = 0;

	if (t->reserved != NULL && rr_idset_find(t->reserved, id, &held) != 0) {
		*taken = true;
		*owner = held;
		return RR_OK;
	}

	if (ids != NULL && rr_idset_find(ids, id, NULL) != 0) {
		*taken = true;
		return RR_OK;
	}

	const rr_idset_t *pending = t->parts[part].pending;
	uint64_t pending_seq = 0;

	/* The job's set is never written, so its floor stays where it was at the hand-off. */
	if (pending != NULL && rr_idset_find_seq(pending, id, &pending_seq, &held) != 0 &&
	    pending_seq >= floor_seq) {
		*taken = true;
		return RR_OK;
	}

	for (size_t i = t->sealed_count; i > 0; i--) {
		uint64_t seq = 0;
		bool found = false;

		if (rr_idindex_partition(t->sealed[i - 1]) != part ||
		    rr_idindex_max_seq(t->sealed[i - 1]) < floor_seq) {
			continue;
		}

		rr_status_t st = rr_idindex_find(t->sealed[i - 1], id, &seq, &found);

		if (st != RR_OK) {
			RR_LOG_ERROR("cannot read an id index, status %d (topic_id = %u, partition = %u, base "
			             "offset = %llu)",
			             (int) st, (unsigned) t->id, (unsigned) part,
			             (unsigned long long) rr_idindex_base_offset(t->sealed[i - 1]));
			return st;
		}

		if (found && seq >= floor_seq && seq < t->next_seq) {
			*taken = true;
			return RR_OK;
		}
	}

	return RR_OK;
}

rr_status_t rr_apply_id_add(apply_topic_t *t, uint32_t part, const uint8_t *id, uint64_t seq)
{
	rr_idset_t **ids = &t->parts[part].ids;

	/* No floor needed: every id added has a sequence at or above the first sequence. */
	if (*ids == NULL) {
		rr_status_t st = rr_idset_create(ids);

		if (st != RR_OK) {
			return st;
		}
	}

	return rr_idset_add(*ids, id, seq, 0);
}

rr_status_t rr_apply_id_settle(apply_topic_t *t, uint32_t part, const uint8_t *id, uint64_t owner,
                               uint64_t seq)
{
	uint64_t held = 0;

	if (owner == 0 || t->reserved == NULL || rr_idset_find(t->reserved, id, &held) == 0 ||
	    held != owner) {
		return RR_ERR_NOT_FOUND;
	}

	rr_status_t st = rr_apply_id_add(t, part, id, seq);

	if (st == RR_OK) {
		rr_idset_release(t->reserved, id, owner);
	}

	return st;
}

void rr_apply_topic_floor_ids(apply_topic_t *t, uint64_t first_seq)
{
	for (uint32_t p = 0; p < t->part_count; p++) {
		rr_idset_t *ids = t->parts[p].ids;

		if (ids == NULL) {
			continue;
		}

		rr_idset_set_floor(ids, first_seq);

		if (rr_idset_prune(ids) != RR_OK) {
			RR_LOG_WARN("cannot shrink the id window (topic_id = %u, partition = %u)",
			            (unsigned) t->id, (unsigned) p);
		}
	}
}

void rr_apply_topic_free_ids(apply_topic_t *t)
{
	rr_idset_destroy(t->reserved);
	t->reserved = NULL;

	for (uint32_t p = 0; p < t->part_count && t->parts != NULL; p++) {
		apply_part_t *part = &t->parts[p];

		rr_idset_destroy(part->ids);
		part->ids = NULL;

		while (part->wait_head != NULL) {
			apply_seal_wait_t *w = part->wait_head;

			part->wait_head = w->next;
			rr_free(w);
		}

		part->wait_tail = NULL;
	}
}

rr_status_t rr_apply_topic_add_sealed(apply_topic_t *t, rr_idindex_t *index)
{
	if (t->sealed_count == t->sealed_cap) {
		size_t cap = t->sealed_cap == 0 ? 8 : t->sealed_cap * 2;
		rr_idindex_t **p = rr_realloc(RR_MEM_TXN, t->sealed, cap * sizeof(*p));

		if (p == NULL) {
			return RR_ERR_NOMEM;
		}

		t->sealed = p;
		t->sealed_cap = cap;
	}

	t->sealed[t->sealed_count++] = index;
	return RR_OK;
}

void rr_apply_topic_trim_sealed(apply_topic_t *t, uint64_t first_seq)
{
	size_t keep = 0;

	for (size_t i = 0; i < t->sealed_count; i++) {
		if (rr_idindex_max_seq(t->sealed[i]) < first_seq) {
			rr_idindex_close(t->sealed[i]);
		} else {
			t->sealed[keep++] = t->sealed[i];
		}
	}

	t->sealed_count = keep;
}

void rr_apply_topic_free_sealed(apply_topic_t *t)
{
	for (size_t i = 0; i < t->sealed_count; i++) {
		rr_idindex_close(t->sealed[i]);
	}

	rr_free(t->sealed);
	t->sealed = NULL;
	t->sealed_count = 0;
	t->sealed_cap = 0;
}

/* Hand the ids of the partition to a job for the sealed file at base. old may be NULL. */
static void start_job(rr_apply_t *a, apply_topic_t *t, uint32_t part, rr_segment_t *old,
                      uint64_t base, uint64_t below)
{
	apply_part_t *p = &t->parts[part];
	rr_status_t st = RR_OK;
	bool made = p->ids == NULL;

	if (made) {
		st = rr_idset_create(&p->ids);
	}

	if (st != RR_OK) {
		RR_LOG_WARN("cannot start the index of a sealed file, reads scan it (status %d, topic_id = "
		            "%u, partition = %u)",
		            (int) st, (unsigned) t->id, (unsigned) part);
		rr_segment_close(old);
		return;
	}

	rr_idset_t *set = p->ids;

	p->pending = set;
	p->ids = NULL;
	st = a->topic_ops.start_seal(a->topic_ops.ctx, &t->def, part, old, base, below, set);

	if (st != RR_OK) {
		RR_LOG_WARN("cannot start the index of a sealed file, the ids stay in memory (status %d, "
		            "topic_id = %u, partition = %u)",
		            (int) st, (unsigned) t->id, (unsigned) part);
		p->pending = NULL;
		p->ids = made ? NULL : set;

		if (made) {
			rr_idset_destroy(set);
		}
	}
}

/* Start the job of each waiting file in turn, until one runs. */
static void start_waiting(rr_apply_t *a, apply_topic_t *t, uint32_t part)
{
	apply_part_t *p = &t->parts[part];

	while (p->pending == NULL && p->wait_head != NULL) {
		apply_seal_wait_t *w = p->wait_head;

		p->wait_head = w->next;

		if (p->wait_head == NULL) {
			p->wait_tail = NULL;
		}

		start_job(a, t, part, NULL, w->base, w->below);
		rr_free(w);
	}
}

void rr_apply_seal_ids(rr_apply_t *a, apply_topic_t *t, uint32_t part, rr_segment_t *old,
                       uint64_t next_seq)
{
	apply_part_t *p = &t->parts[part];

	if (a->topic_ops.start_seal == NULL || !t->has_def) {
		rr_segment_close(old);
		return;
	}

	uint64_t base = rr_segment_base_offset(old);

	if (p->pending == NULL && p->wait_head == NULL) {
		start_job(a, t, part, old, base, next_seq);
		return;
	}

	/* Two jobs of one partition never overlap: the rest of the first belongs to the next one. */
	apply_seal_wait_t *w = RR_NEW(RR_MEM_TXN, apply_seal_wait_t);

	rr_segment_close(old);

	if (w == NULL) {
		RR_LOG_WARN("cannot queue the index of a sealed file, the ids stay in memory (topic_id = "
		            "%u, partition = %u, base offset = %llu)",
		            (unsigned) t->id, (unsigned) part, (unsigned long long) base);
		return;
	}

	w->base = base;
	w->below = next_seq;

	if (p->wait_tail != NULL) {
		p->wait_tail->next = w;
	} else {
		p->wait_head = w;
	}

	p->wait_tail = w;
}

void rr_apply_note_sealed(rr_apply_t *a, uint32_t topic_id, uint32_t part, rr_segment_t *old,
                          uint64_t next_seq)
{
	size_t ti = rr_apply_find_topic(a, topic_id);

	if (ti == SIZE_MAX) {
		rr_segment_close(old);
		return;
	}

	rr_apply_seal_ids(a, &a->topics[ti], part, old, next_seq);
}

bool rr_apply_seal_waits(const rr_apply_t *a, uint32_t topic_id, uint32_t part,
                         uint64_t base_offset)
{
	size_t ti = rr_apply_find_topic(a, topic_id);

	if (ti == SIZE_MAX || part >= a->topics[ti].part_count) {
		return false;
	}

	for (const apply_seal_wait_t *w = a->topics[ti].parts[part].wait_head; w != NULL; w = w->next) {
		if (w->base == base_offset) {
			return true;
		}
	}

	return false;
}

rr_status_t rr_apply_seal_done(rr_apply_t *a, uint32_t topic_id, uint32_t part,
                               const rr_idset_t *ids, rr_idindex_t *ix,
                               const rr_idindex_entry_t *rest, size_t n_rest)
{
	size_t ti = rr_apply_find_topic(a, topic_id);

	if (ti == SIZE_MAX || ids == NULL || part >= a->topics[ti].part_count ||
	    a->topics[ti].parts[part].pending != ids) {
		return RR_ERR_NOT_FOUND;
	}

	apply_topic_t *t = &a->topics[ti];
	apply_part_t *p = &t->parts[part];
	uint64_t first = atomic_load_explicit(&t->marks->first, memory_order_relaxed);
	bool keep = ix != NULL && rr_idindex_max_seq(ix) >= first;

	/* Room first, so that nothing below can fail once the index is in. */
	if (keep && rr_apply_topic_add_sealed(t, ix) != RR_OK) {
		return RR_ERR_NOMEM;
	}

	for (size_t i = 0; i < n_rest; i++) {
		if (rest[i].seq < first) {
			continue;
		}

		rr_status_t st = rr_apply_id_add(t, part, rest[i].id, rest[i].seq);

		if (st != RR_OK && st != RR_ERR_EXISTS) {
			if (keep) {
				t->sealed_count--;
			}

			return st;
		}
	}

	if (ix != NULL && !keep) {
		rr_idindex_close(ix);
	}

	p->pending = NULL;
	start_waiting(a, t, part);
	return RR_OK;
}
