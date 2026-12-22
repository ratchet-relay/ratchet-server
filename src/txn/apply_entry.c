/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>

#include "ratchet/core/assert.h"
#include "ratchet/core/log.h"
#include "ratchet/format/partition.h"
#include "ratchet/format/setting_payload.h"
#include "ratchet/format/txn_payload.h"
#include "txn_writer_internal.h"

/* Check every message of the payload names a live topic. Nothing changes. */
static rr_status_t check_topics(const rr_apply_t *a, rr_txn_reader_t r)
{
	for (uint32_t i = 0; i < r.msg_count; i++) {
		rr_txn_msg_t m;
		rr_status_t st = rr_txn_reader_next(&r, &m);

		if (st != RR_OK) {
			return st;
		}

		if (rr_apply_find_topic(a, m.topic_id) == SIZE_MAX) {
			return m.topic_id != 0 && m.topic_id <= a->topic_id_hwm ? RR_ERR_NOT_FOUND
			                                                        : RR_ERR_CORRUPT;
		}
	}

	return rr_txn_reader_finish(&r);
}

/*
 * Give every new message its topic sequence, in log order. A message whose id is in the window of
 * its topic is dropped and counted: v gets its ordinal and it gets no sequence. A reservation of
 * owner (a PREPARE) turns into the message. RR_ERR_NOT_FOUND when a message names a topic that was
 * dropped: nothing is assigned.
 */
static rr_status_t assign(rr_apply_t *a, rr_txn_reader_t r, uint64_t owner, apply_verdict_t *v,
                          uint32_t *dropped)
{
	rr_status_t st = check_topics(a, r);

	*dropped = 0;

	if (st != RR_OK) {
		return st;
	}

	for (uint32_t i = 0; i < r.msg_count; i++) {
		rr_txn_msg_t m;

		st = rr_txn_reader_next(&r, &m);

		if (st != RR_OK) {
			return RR_ERR_CORRUPT;
		}

		apply_topic_t *t = &a->topics[rr_apply_find_topic(a, m.topic_id)];
		uint64_t holder = 0;
		uint32_t part = rr_partition_for(m.rec.idem_key, t->part_count);

		bool taken = false;

		st = rr_apply_id_probe(t, part, m.rec.idem_key, &taken, &holder);

		if (st != RR_OK) {
			return st;
		}

		if (!taken) {
			st = rr_apply_id_add(t, part, m.rec.idem_key, t->next_seq);
		} else if (owner != 0 && holder == owner) {
			st = rr_apply_id_settle(t, part, m.rec.idem_key, owner, t->next_seq);
		} else {
			v->msg_count = r.msg_count;
			st = rr_apply_verdict_drop(v, i);

			if (st != RR_OK) {
				return st;
			}

			(*dropped)++;
			continue;
		}

		if (st != RR_OK) {
			return st;
		}

		t->next_seq++;
	}

	return RR_OK;
}

rr_status_t rr_apply_messages(rr_apply_t *a, const rr_txn_reader_t *r, uint64_t commit_ts_us,
                              uint64_t owner, apply_verdict_t *v, uint32_t *dropped)
{
	*dropped = 0;

	if (commit_ts_us > a->last_commit_ts_us) {
		a->last_commit_ts_us = commit_ts_us;
	}

	if (r->msg_count == 0) {
		return RR_OK;
	}

	rr_status_t st = assign(a, *r, owner, v, dropped);

	if (st == RR_ERR_NOT_FOUND) {
		RR_LOG_WARN("a transaction names a dropped topic and is ignored (commit time = %llu)",
		            (unsigned long long) commit_ts_us);
		v->flags |= APPLY_VERDICT_IGNORED;
		return RR_OK;
	}

	return st != RR_OK ? RR_ERR_CORRUPT : RR_OK;
}

static rr_status_t apply_commit(rr_apply_t *a, const rr_txlog_entry_t *e, apply_verdict_t *v)
{
	rr_txn_reader_t r;

	if (rr_txn_reader_open(e->payload, e->payload_len, &r) != RR_OK || r.decision) {
		return RR_ERR_CORRUPT;
	}

	uint32_t dropped = 0;
	rr_status_t st = rr_apply_messages(a, &r, r.commit_ts_us, 0, v, &dropped);

	if (st == RR_OK) {
		st = rr_apply_result_add(a, e->index, dropped, false, 0);
	}

	return st;
}

static bool is_decision(const rr_txlog_entry_t *e)
{
	return e->payload_len >= 2 && e->payload[1] == RR_TXN_FLAG_DECISION;
}

static bool is_timed(const rr_txlog_entry_t *e)
{
	return e->kind == RR_TXLOG_COMMIT || e->kind == RR_TXLOG_TOPIC_CREATE ||
	       e->kind == RR_TXLOG_ACL || e->kind == RR_TXLOG_PREPARE || e->kind == RR_TXLOG_ABORT ||
	       e->kind == RR_TXLOG_CURSOR || e->kind == RR_TXLOG_LEASE || e->kind == RR_TXLOG_DETACH ||
	       e->kind == RR_TXLOG_TOPIC_DROP || e->kind == RR_TXLOG_TOPIC_ALTER ||
	       e->kind == RR_TXLOG_TOPIC_EXT || e->kind == RR_TXLOG_EXT_FILE ||
	       e->kind == RR_TXLOG_TOPIC_ATTACH || e->kind == RR_TXLOG_TOPIC_DETACH;
}

static bool is_untimed(const rr_txlog_entry_t *e)
{
	return e->kind == RR_TXLOG_SETTING || e->kind == RR_TXLOG_CONFIG ||
	       e->kind == RR_TXLOG_GROUP_SET || e->kind == RR_TXLOG_FOUNDING_LIST ||
	       e->kind == RR_TXLOG_NOOP;
}

/*
 * The decide half of an entry: the tables in memory and the outcome for the client. v gets what
 * the store half cannot derive from the entry.
 */
static rr_status_t decide_entry(rr_apply_t *a, const rr_txlog_entry_t *e, apply_verdict_t *v)
{
	if (e->kind == RR_TXLOG_COMMIT && !is_decision(e)) {
		return apply_commit(a, e, v);
	}

	switch (e->kind) {
		case RR_TXLOG_COMMIT:
		case RR_TXLOG_ABORT:
			return rr_apply_decision_entry(a, e, v);
		case RR_TXLOG_PREPARE:
			return rr_apply_prepare_entry(a, e);
		case RR_TXLOG_TOPIC_CREATE:
			return rr_apply_topic_create(a, e, v);
		case RR_TXLOG_CURSOR:
			return rr_apply_cursor_entry(a, e);
		case RR_TXLOG_LEASE:
			return rr_apply_lease_entry(a, e);
		case RR_TXLOG_DETACH:
			return rr_apply_detach_entry(a, e, v);
		case RR_TXLOG_TOPIC_ATTACH:
			return rr_apply_attach_entry(a, e, v);
		case RR_TXLOG_TOPIC_DROP:
		case RR_TXLOG_TOPIC_DETACH:
			return rr_apply_drop_entry(a, e, v);
		case RR_TXLOG_TOPIC_ALTER:
			return rr_apply_alter_entry(a, e, v);
		case RR_TXLOG_TOPIC_EXT:
			return rr_apply_ext_entry(a, e, v);
		case RR_TXLOG_EXT_FILE:
			return rr_apply_extfile_entry(a, e);
		case RR_TXLOG_ACL:
			return rr_apply_acl_entry(a, e);
		case RR_TXLOG_CONFIG:
			return rr_apply_members_config_entry(a, e);
		case RR_TXLOG_GROUP_SET:
			return rr_apply_group_set_entry(a, e);
		case RR_TXLOG_FOUNDING_LIST:
			return rr_apply_members_founding_entry(a, e);
		case RR_TXLOG_SETTING: {
			rr_setting_change_t change;

			/* The server applies the value: the settings live in the checkpoint file, not here. */
			return rr_setting_decode(e->payload, e->payload_len, &change) != RR_OK ? RR_ERR_CORRUPT
			                                                                       : RR_OK;
		}
		default:
			return RR_OK;
	}
}

#ifdef RR_TEST_HOOKS
/* Both halves gave the messages of the entry the same sequences. */
static void check_sequences(const rr_apply_t *a)
{
	RR_ASSERT(a->topic_count == a->store.topic_count);

	for (size_t i = 0; i < a->topic_count; i++) {
		RR_ASSERT(a->topics[i].id == a->store.topics[i].id);
		RR_ASSERT(a->topics[i].next_seq == a->store.topics[i].next_seq);
	}
}
#endif

/* Hand a decided entry to the store thread. */
static rr_status_t pass_on(rr_apply_t *a, const rr_txlog_entry_t *e, apply_verdict_t *v,
                           bool may_keep, bool *kept)
{
	bool detach = e->kind == RR_TXLOG_DETACH && (v->flags & APPLY_VERDICT_IGNORED) == 0;
	rr_status_t st = rr_apply_store_push(&a->store, e, v, a->ext_role, may_keep, kept);

	if (st == RR_OK && detach) {
		a->detach_wait++;
	}

	return st;
}

rr_status_t rr_apply_entry(rr_apply_t *a, const rr_txlog_entry_t *e)
{
	bool kept = false;

	return rr_apply_entry_keep(a, e, true, &kept);
}

rr_status_t rr_apply_entry_keep(rr_apply_t *a, const rr_txlog_entry_t *e, bool may_keep, bool *kept)
{
	*kept = false;

	if (rr_apply_stopped(a)) {
		return RR_ERR_IO;
	}

	if (e->index <= a->applied_index) {
		return RR_OK;
	}

	if (e->index != a->applied_index + 1) {
		return RR_ERR_INVALID;
	}

	bool timed = is_timed(e);

	if (!timed && !is_untimed(e)) {
		return RR_ERR_UNIMPL;
	}

	apply_verdict_t v = {.index = e->index};
	bool hooks = timed && !a->topic_ops.definitions_only;

	if (timed) {
		a->entry_refused = RR_OK;
	}

	rr_status_t st = decide_entry(a, e, &v);
	bool decided = st == RR_OK;

	if (decided && a->store.running) {
		st = pass_on(a, e, &v, may_keep, kept);
		decided = st == RR_OK;
	} else {
		if (decided) {
			st = rr_apply_store_entry(&a->store, e, &v);

			/* Nothing can read the entry back: a queued run keeps it whatever may_keep says. */
			*kept = st == RR_OK && rr_apply_writer_written(&a->store) < e->index;
		}

		rr_apply_verdict_free(&v);
	}

	if (st == RR_OK && hooks &&
	    (e->kind == RR_TXLOG_TOPIC_CREATE || e->kind == RR_TXLOG_TOPIC_DROP ||
	     e->kind == RR_TXLOG_TOPIC_EXT || e->kind == RR_TXLOG_TOPIC_ATTACH ||
	     e->kind == RR_TXLOG_TOPIC_DETACH)) {
		rr_apply_ext_check(a);
	}

	if (st != RR_OK && e->kind == RR_TXLOG_SETTING) {
		RR_LOG_ERROR("apply of log index %llu failed: the setting entry is not valid, apply "
		             "stopped",
		             (unsigned long long) e->index);
		a->broken = true;
		return st;
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("apply of log index %llu failed, status %d, apply stopped",
		             (unsigned long long) e->index, (int) st);

		if (!decided) {
			a->broken = true;
		}

		return st;
	}

#ifdef RR_TEST_HOOKS
	if (e->kind == RR_TXLOG_COMMIT && !a->store.running) {
		check_sequences(a);
	}
#endif

	if (e->index == a->watch_index) {
		a->watch_result = a->entry_refused;
		a->watch_done = true;
	}

	a->applied_index = e->index;
	return RR_OK;
}

void rr_apply_watch(rr_apply_t *a, uint64_t index)
{
	a->watch_index = index;
	a->watch_result = RR_OK;
	a->watch_done = false;
}

bool rr_apply_stopped(const rr_apply_t *a)
{
	if (a->store.running) {
		return a->broken || atomic_load_explicit(&a->store.fail_st, memory_order_acquire) != RR_OK;
	}

	return a->broken || a->store.failed;
}

bool rr_apply_watch_result(const rr_apply_t *a, rr_status_t *status)
{
	*status = a->watch_result;
	return a->watch_done;
}
