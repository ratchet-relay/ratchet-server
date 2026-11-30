#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "txn_apply_internal.h"

/* Prune the decided table once per this many decisions. */
#define PRUNE_EVERY 1024u

void rr_apply_set_log_ops(rr_apply_t *a, const rr_apply_log_ops_t *ops)
{
	a->log_ops = *ops;
}

void rr_apply_set_decided_retention(rr_apply_t *a, uint64_t retention_us)
{
	a->decided_retention_us = retention_us;
}

void rr_apply_prepared_free(rr_apply_t *a)
{
	for (size_t i = 0; i < a->prepared_count; i++) {
		rr_free(a->prepared[i].principal);
	}

	rr_free(a->prepared);
	rr_free(a->decided);
	rr_free(a->prepare_buf);
	a->prepared = NULL;
	a->decided = NULL;
	a->prepare_buf = NULL;
	a->prepared_count = 0;
	a->decided_count = 0;
}

static size_t prepared_lower(const rr_apply_t *a, uint64_t index)
{
	size_t lo = 0;
	size_t hi = a->prepared_count;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;

		if (a->prepared[mid].index < index) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}

	return lo;
}

static size_t decided_lower(const rr_apply_t *a, uint64_t index)
{
	size_t lo = 0;
	size_t hi = a->decided_count;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;

		if (a->decided[mid].index < index) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}

	return lo;
}

static void fill_info(const apply_prepared_t *p, rr_prepared_info_t *out)
{
	out->index = p->index;
	out->producer_id = p->producer_id;
	out->txn_seq = p->txn_seq;
	out->prepare_ts_us = p->prepare_ts_us;
	out->payload_len = p->payload_len;
	out->msg_count = p->msg_count;
	out->principal = p->principal;
	out->principal_len = p->principal_len;
}

size_t rr_apply_prepared_count(const rr_apply_t *a)
{
	return a->prepared_count;
}

uint64_t rr_apply_prepared_bytes(const rr_apply_t *a)
{
	return a->prepared_bytes;
}

rr_status_t rr_apply_prepared_oldest(const rr_apply_t *a, uint64_t *index)
{
	if (a->prepared_count == 0) {
		return RR_ERR_NOT_FOUND;
	}

	*index = a->prepared[0].index;
	return RR_OK;
}

rr_status_t rr_apply_prepared_at(const rr_apply_t *a, size_t i, rr_prepared_info_t *out)
{
	if (i >= a->prepared_count) {
		return RR_ERR_NOT_FOUND;
	}

	fill_info(&a->prepared[i], out);
	return RR_OK;
}

rr_status_t rr_apply_prepared_find(const rr_apply_t *a, uint64_t index, rr_prepared_info_t *out)
{
	size_t i = prepared_lower(a, index);

	if (i >= a->prepared_count || a->prepared[i].index != index) {
		return RR_ERR_NOT_FOUND;
	}

	fill_info(&a->prepared[i], out);
	return RR_OK;
}

rr_status_t rr_apply_decided_find(const rr_apply_t *a, uint64_t index, rr_txn_outcome_t *outcome)
{
	size_t i = decided_lower(a, index);

	if (i >= a->decided_count || a->decided[i].index != index) {
		return RR_ERR_NOT_FOUND;
	}

	*outcome = (rr_txn_outcome_t) a->decided[i].outcome;
	return RR_OK;
}

uint64_t rr_apply_decision_result(const rr_apply_t *a, rr_status_t *status)
{
	*status = a->decision_result;
	return a->decision_result_index;
}

bool rr_apply_decided_owned_by(const rr_apply_t *a, uint64_t index, const uint8_t *principal,
                               size_t principal_len)
{
	static const uint8_t unknown[RR_PRINCIPAL_HASH_BYTES] = {0};
	uint8_t hash[RR_PRINCIPAL_HASH_BYTES];
	size_t i = decided_lower(a, index);

	if (i >= a->decided_count || a->decided[i].index != index ||
	    memcmp(a->decided[i].owner, unknown, sizeof(unknown)) == 0 ||
	    rr_principal_hash(principal, principal_len, hash) != RR_OK) {
		return false;
	}

	return memcmp(a->decided[i].owner, hash, sizeof(hash)) == 0;
}

rr_status_t rr_apply_prepared_load(rr_apply_t *a, const rr_prepared_row_t *rows, size_t count)
{
	for (size_t i = 0; i < count; i++) {
		if (rows[i].principal == NULL || rows[i].principal_len == 0 ||
		    (i > 0 && rows[i].index <= rows[i - 1].index)) {
			return RR_ERR_INVALID;
		}
	}

	for (size_t i = 0; i < count; i++) {
		rr_status_t st = rr_apply_prepared_add(a, &rows[i]);

		if (st != RR_OK) {
			return st;
		}
	}

	return RR_OK;
}

rr_status_t rr_apply_prepared_add(rr_apply_t *a, const rr_prepared_row_t *row)
{
	if (a->prepared_count == a->prepared_cap) {
		size_t cap = a->prepared_cap == 0 ? 16 : a->prepared_cap * 2;
		apply_prepared_t *p = rr_realloc(RR_MEM_TXN, a->prepared, cap * sizeof(*p));

		if (p == NULL) {
			return RR_ERR_NOMEM;
		}

		a->prepared = p;
		a->prepared_cap = cap;
	}

	uint8_t *principal = rr_alloc(RR_MEM_TXN, row->principal_len);

	if (principal == NULL) {
		return RR_ERR_NOMEM;
	}

	memcpy(principal, row->principal, row->principal_len);

	size_t at = prepared_lower(a, row->index);

	memmove(&a->prepared[at + 1], &a->prepared[at],
	        (a->prepared_count - at) * sizeof(*a->prepared));
	a->prepared[at] = (apply_prepared_t) {.index = row->index,
	                                      .producer_id = row->producer_id,
	                                      .txn_seq = row->txn_seq,
	                                      .prepare_ts_us = row->prepare_ts_us,
	                                      .payload_len = row->payload_len,
	                                      .msg_count = row->msg_count,
	                                      .principal = principal,
	                                      .principal_len = row->principal_len};
	a->prepared_count++;
	a->prepared_bytes += row->payload_len;
	return RR_OK;
}

rr_status_t rr_apply_decided_add(rr_apply_t *a, uint64_t index, uint64_t decided_ts_us,
                                 rr_txn_outcome_t outcome,
                                 const uint8_t owner[RR_PRINCIPAL_HASH_BYTES])
{
	size_t at = decided_lower(a, index);

	if (at < a->decided_count && a->decided[at].index == index) {
		return RR_OK;
	}

	if (a->decided_count == a->decided_cap) {
		size_t cap = a->decided_cap == 0 ? 64 : a->decided_cap * 2;
		apply_decided_t *d = rr_realloc(RR_MEM_TXN, a->decided, cap * sizeof(*d));

		if (d == NULL) {
			return RR_ERR_NOMEM;
		}

		a->decided = d;
		a->decided_cap = cap;
	}

	memmove(&a->decided[at + 1], &a->decided[at], (a->decided_count - at) * sizeof(*a->decided));
	a->decided[at] = (apply_decided_t) {
	    .index = index, .decided_ts_us = decided_ts_us, .outcome = (uint8_t) outcome};
	memcpy(a->decided[at].owner, owner, RR_PRINCIPAL_HASH_BYTES);
	a->decided_count++;
	return RR_OK;
}

size_t rr_apply_decided_count(const rr_apply_t *a)
{
	return a->decided_count;
}

rr_status_t rr_apply_decided_at(const rr_apply_t *a, size_t i, rr_decided_row_t *out)
{
	if (i >= a->decided_count) {
		return RR_ERR_NOT_FOUND;
	}

	out->index = a->decided[i].index;
	out->decided_ts_us = a->decided[i].decided_ts_us;
	out->outcome = (rr_txn_outcome_t) a->decided[i].outcome;
	memcpy(out->owner, a->decided[i].owner, RR_PRINCIPAL_HASH_BYTES);
	return RR_OK;
}

static void prune_decided(rr_apply_t *a, uint64_t now_us)
{
	if (a->decided_retention_us == 0 || now_us < a->decided_retention_us) {
		return;
	}

	uint64_t cutoff = now_us - a->decided_retention_us;
	size_t keep = 0;

	for (size_t i = 0; i < a->decided_count; i++) {
		if (a->decided[i].decided_ts_us >= cutoff) {
			a->decided[keep++] = a->decided[i];
		}
	}

	a->decided_count = keep;
}

rr_status_t rr_apply_prepare_entry(rr_apply_t *a, const rr_txlog_entry_t *e)
{
	rr_txn_reader_t r;

	if (rr_txn_reader_open(e->payload, e->payload_len, &r) != RR_OK || r.decision ||
	    r.principal == NULL) {
		return RR_ERR_CORRUPT;
	}

	uint32_t count = r.msg_count;
	bool dropped = false;

	for (uint32_t i = 0; i < count; i++) {
		rr_txn_msg_t m;

		if (rr_txn_reader_next(&r, &m) != RR_OK) {
			return RR_ERR_CORRUPT;
		}

		if (rr_apply_find_topic(a, m.topic_id) == SIZE_MAX) {
			if (m.topic_id == 0 || m.topic_id > a->topic_id_hwm) {
				return RR_ERR_CORRUPT;
			}

			dropped = true;
		}
	}

	if (rr_txn_reader_finish(&r) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	if (dropped) {
		RR_LOG_WARN("prepare at log index %llu names a dropped topic and is ignored",
		            (unsigned long long) e->index);

		if (r.commit_ts_us > a->last_commit_ts_us) {
			a->last_commit_ts_us = r.commit_ts_us;
		}

		return RR_OK;
	}

	bool conflict = false;
	rr_status_t rs = rr_apply_ids_reserve(a, e->payload, e->payload_len, e->index, &conflict);

	if (rs != RR_OK) {
		return rs;
	}

	if (conflict) {
		RR_LOG_WARN("prepare at log index %llu is rejected: a message id is already taken",
		            (unsigned long long) e->index);

		if (r.commit_ts_us > a->last_commit_ts_us) {
			a->last_commit_ts_us = r.commit_ts_us;
		}

		return rr_apply_result_add(a, e->index, 0, true);
	}

	rr_prepared_row_t row = {.index = e->index,
	                         .producer_id = r.producer_id,
	                         .txn_seq = r.txn_seq,
	                         .prepare_ts_us = r.commit_ts_us,
	                         .payload_len = e->payload_len,
	                         .msg_count = count,
	                         .principal = r.principal,
	                         .principal_len = r.principal_len};

	if (r.commit_ts_us > a->last_commit_ts_us) {
		a->last_commit_ts_us = r.commit_ts_us;
	}

	return rr_apply_prepared_add(a, &row);
}

rr_status_t rr_apply_read_prepare(rr_apply_t *a, const apply_prepared_t *p)
{
	if (a->log_ops.read_prepare == NULL) {
		return RR_ERR_UNIMPL;
	}

	if (a->prepare_buf_cap < p->payload_len) {
		uint8_t *buf = rr_realloc(RR_MEM_TXN, a->prepare_buf, p->payload_len);

		if (buf == NULL) {
			return RR_ERR_NOMEM;
		}

		a->prepare_buf = buf;
		a->prepare_buf_cap = p->payload_len;
	}

	return a->log_ops.read_prepare(a->log_ops.ctx, p->index, a->prepare_buf, p->payload_len);
}

static void remove_prepared(rr_apply_t *a, size_t at)
{
	a->prepared_bytes -= a->prepared[at].payload_len;
	rr_free(a->prepared[at].principal);
	memmove(&a->prepared[at], &a->prepared[at + 1],
	        (a->prepared_count - at - 1) * sizeof(*a->prepared));
	a->prepared_count--;
}

static rr_status_t payload_names_topic(const uint8_t *payload, size_t len, uint32_t topic_id,
                                       bool *names)
{
	rr_txn_reader_t r;

	*names = false;

	if (rr_txn_reader_open(payload, len, &r) != RR_OK || r.decision) {
		return RR_ERR_CORRUPT;
	}

	for (uint32_t i = 0; i < r.msg_count; i++) {
		rr_txn_msg_t m;

		if (rr_txn_reader_next(&r, &m) != RR_OK) {
			return RR_ERR_CORRUPT;
		}

		if (m.topic_id == topic_id) {
			*names = true;
		}
	}

	return rr_txn_reader_finish(&r);
}

rr_status_t rr_apply_prepared_topic_count(rr_apply_t *a, uint32_t topic_id, size_t *count)
{
	*count = 0;

	for (size_t i = 0; i < a->prepared_count; i++) {
		bool names = false;
		rr_status_t st = rr_apply_read_prepare(a, &a->prepared[i]);

		if (st == RR_OK) {
			st = payload_names_topic(a->prepare_buf, a->prepared[i].payload_len, topic_id, &names);
		}

		if (st != RR_OK) {
			return st;
		}

		*count += names ? 1u : 0u;
	}

	return RR_OK;
}

rr_status_t rr_apply_prepared_abort_topic(rr_apply_t *a, uint32_t topic_id, uint64_t ts_us,
                                          size_t *aborted)
{
	*aborted = 0;

	for (size_t i = a->prepared_count; i > 0; i--) {
		const apply_prepared_t *p = &a->prepared[i - 1];
		uint8_t owner[RR_PRINCIPAL_HASH_BYTES];
		uint64_t index = p->index;
		bool names = false;
		rr_status_t st = rr_apply_read_prepare(a, p);

		if (st == RR_OK) {
			st = payload_names_topic(a->prepare_buf, p->payload_len, topic_id, &names);
		}

		if (st != RR_OK) {
			return st;
		}

		if (!names) {
			continue;
		}

		st = rr_principal_hash(p->principal, p->principal_len, owner);

		if (st != RR_OK) {
			return st;
		}

		st = rr_apply_ids_release(a, a->prepare_buf, p->payload_len, index);

		if (st != RR_OK) {
			return st;
		}

		remove_prepared(a, i - 1);
		st = rr_apply_decided_add(a, index, ts_us, RR_TXN_OUTCOME_ABORTED, owner);

		if (st != RR_OK) {
			return st;
		}

		(*aborted)++;
	}

	return RR_OK;
}

rr_status_t rr_apply_decision_entry(rr_apply_t *a, const rr_txlog_entry_t *e)
{
	rr_txn_reader_t d;
	bool commit = e->kind == RR_TXLOG_COMMIT;

	if (rr_txn_reader_open(e->payload, e->payload_len, &d) != RR_OK || !d.decision) {
		return RR_ERR_CORRUPT;
	}

	a->decision_result_index = e->index;

	size_t at = prepared_lower(a, d.prepare_index);

	if (at >= a->prepared_count || a->prepared[at].index != d.prepare_index) {
		RR_LOG_WARN("decision at log index %llu names transaction %llu that is not prepared",
		            (unsigned long long) e->index, (unsigned long long) d.prepare_index);
		a->decision_result = RR_ERR_NOT_FOUND;

		if (d.commit_ts_us > a->last_commit_ts_us) {
			a->last_commit_ts_us = d.commit_ts_us;
		}

		return RR_OK;
	}

	if (commit) {
		rr_txn_reader_t r;
		const apply_prepared_t *p = &a->prepared[at];
		rr_status_t st = rr_apply_read_prepare(a, p);

		if (st != RR_OK) {
			return st;
		}

		if (rr_txn_reader_open(a->prepare_buf, p->payload_len, &r) != RR_OK || r.decision ||
		    r.principal == NULL) {
			return RR_ERR_CORRUPT;
		}

		uint32_t dropped = 0;

		st = rr_apply_messages(a, a->prepare_buf, p->payload_len, &r, d.commit_ts_us, p->index,
		                       &dropped);

		if (st != RR_OK) {
			return st;
		}
	} else {
		const apply_prepared_t *p = &a->prepared[at];
		rr_status_t st = rr_apply_read_prepare(a, p);

		if (st == RR_OK) {
			st = rr_apply_ids_release(a, a->prepare_buf, p->payload_len, p->index);
		}

		if (st != RR_OK) {
			return st;
		}

		if (d.commit_ts_us > a->last_commit_ts_us) {
			a->last_commit_ts_us = d.commit_ts_us;
		}
	}

	uint8_t owner[RR_PRINCIPAL_HASH_BYTES];
	rr_status_t st =
	    rr_principal_hash(a->prepared[at].principal, a->prepared[at].principal_len, owner);

	if (st != RR_OK) {
		return st;
	}

	remove_prepared(a, at);
	st = rr_apply_decided_add(a, d.prepare_index, d.commit_ts_us,
	                          commit ? RR_TXN_OUTCOME_COMMITTED : RR_TXN_OUTCOME_ABORTED, owner);

	if (st != RR_OK) {
		return st;
	}

	if (++a->decided_since_prune >= PRUNE_EVERY) {
		a->decided_since_prune = 0;
		prune_decided(a, d.commit_ts_us);
	}

	a->decision_result = RR_OK;
	return RR_OK;
}
