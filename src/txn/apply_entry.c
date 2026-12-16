/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/format/partition.h"
#include "ratchet/format/setting_payload.h"
#include "ratchet/format/txn_payload.h"
#include "txn_apply_internal.h"

_Static_assert(RR_EXT_ENTRY_NOOP == RR_TXLOG_NOOP && RR_EXT_ENTRY_CONFIG == RR_TXLOG_CONFIG &&
                   RR_EXT_ENTRY_PREPARE == RR_TXLOG_PREPARE &&
                   RR_EXT_ENTRY_COMMIT == RR_TXLOG_COMMIT && RR_EXT_ENTRY_ABORT == RR_TXLOG_ABORT &&
                   RR_EXT_ENTRY_TOPIC_CREATE == RR_TXLOG_TOPIC_CREATE &&
                   RR_EXT_ENTRY_ACL == RR_TXLOG_ACL && RR_EXT_ENTRY_CURSOR == RR_TXLOG_CURSOR &&
                   RR_EXT_ENTRY_LEASE == RR_TXLOG_LEASE && RR_EXT_ENTRY_DETACH == RR_TXLOG_DETACH &&
                   RR_EXT_ENTRY_TOPIC_DROP == RR_TXLOG_TOPIC_DROP &&
                   RR_EXT_ENTRY_TOPIC_ALTER == RR_TXLOG_TOPIC_ALTER &&
                   RR_EXT_ENTRY_TOPIC_EXT == RR_TXLOG_TOPIC_EXT &&
                   RR_EXT_ENTRY_EXT_FILE == RR_TXLOG_EXT_FILE &&
                   RR_EXT_ENTRY_TOPIC_ATTACH == RR_TXLOG_TOPIC_ATTACH &&
                   RR_EXT_ENTRY_TOPIC_DETACH == RR_TXLOG_TOPIC_DETACH,
               "the extension entry kinds match the log format");

static int slot_cmp(const void *pa, const void *pb)
{
	const apply_slot_t *a = pa;
	const apply_slot_t *b = pb;

	if (a->topic_idx != b->topic_idx) {
		return a->topic_idx < b->topic_idx ? -1 : 1;
	}

	if (a->part != b->part) {
		return a->part < b->part ? -1 : 1;
	}

	if (a->seq != b->seq) {
		return a->seq < b->seq ? -1 : 1;
	}

	return 0;
}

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
 * Give every new message its topic sequence and partition, in log order. A message whose id is in
 * the window of its topic is dropped and counted: it gets no slot and no sequence. A reservation
 * of owner (a PREPARE) turns into the message. RR_ERR_NOT_FOUND when a message names a topic that
 * was dropped: nothing is assigned.
 */
static rr_status_t assign(rr_apply_t *a, rr_txn_reader_t r, uint64_t owner, uint32_t *kept,
                          uint32_t *dropped)
{
	rr_status_t st = check_topics(a, r);

	*kept = 0;
	*dropped = 0;

	if (st != RR_OK) {
		return st;
	}

	for (uint32_t i = 0; i < r.msg_count; i++) {
		rr_txn_msg_t m;
		size_t pos = r.pos;

		st = rr_txn_reader_next(&r, &m);

		if (st != RR_OK) {
			return RR_ERR_CORRUPT;
		}

		apply_topic_t *t = &a->topics[rr_apply_find_topic(a, m.topic_id)];
		uint64_t seq = t->next_seq;
		uint64_t holder = 0;
		uint32_t part = rr_partition_for(m.rec.idem_key, t->part_count);

		bool taken = false;

		st = rr_apply_id_probe(t, part, m.rec.idem_key, &taken, &holder);

		if (st != RR_OK) {
			return st;
		}

		if (!taken) {
			st = rr_apply_id_add(t, part, m.rec.idem_key, seq);
		} else if (owner != 0 && holder == owner) {
			st = rr_apply_id_settle(t, part, m.rec.idem_key, owner, seq);
		} else {
			(*dropped)++;
			continue;
		}

		if (st != RR_OK) {
			return st;
		}

		a->slots[*kept].topic_idx = (uint32_t) (t - a->topics);
		a->slots[*kept].part = part;
		a->slots[*kept].seq = t->next_seq++;
		a->slots[*kept].pos = pos;
		(*kept)++;
	}

	return RR_OK;
}

static rr_status_t fill_view(const uint8_t *payload, size_t len, uint64_t commit_ts_us,
                             const apply_slot_t *s, rr_message_view_t *v)
{
	rr_record_t rec;
	size_t used;
	size_t start = s->pos + RR_TXN_MSG_PREFIX_BYTES;
	rr_status_t st = rr_record_decode(payload + start, len - start, &rec, &used);

	if (st != RR_OK) {
		return st;
	}

	v->topic_seq = s->seq;
	v->commit_ts_us = commit_ts_us;
	v->payload_tag = rec.payload_tag;
	memcpy(v->idem_key, rec.idem_key, RR_IDEM_KEY_BYTES);
	v->hdr_block = rec.hdr_block;
	v->hdr_block_len = rec.hdr_block_len;
	v->key = rec.key;
	v->key_len = rec.key_len;
	v->value = rec.value;
	v->value_len = rec.value_len;
	return RR_OK;
}

/*
 * Start a new segment when this one has reached segment_bytes. Only a topic with a config rolls,
 * and a partition whose last sealed file still has a job waits for it.
 */
static rr_status_t roll_if_full(rr_apply_t *a, const apply_topic_t *t, uint32_t part_no,
                                apply_part_t *part)
{
	if (a->topic_ops.roll == NULL || !t->has_def ||
	    rr_segment_size_bytes(part->seg) < t->def.segment_bytes ||
	    rr_segment_next_offset(part->seg) == rr_segment_base_offset(part->seg)) {
		return RR_OK;
	}

	if (part->pending != NULL && a->topic_ops.seal_wait != NULL) {
		a->topic_ops.seal_wait(a->topic_ops.ctx, &t->def, part_no);
	}

	if (part->pending != NULL) {
		if (!part->grow_warned) {
			RR_LOG_WARN("a partition file grows past segment_bytes: the index of its last sealed "
			            "file failed or stalls (topic_id = %u, partition = %u, segment_bytes = "
			            "%llu)",
			            (unsigned) t->id, (unsigned) part_no,
			            (unsigned long long) t->def.segment_bytes);
			part->grow_warned = true;
		}

		return RR_OK;
	}

	rr_segment_t *fresh = NULL;
	rr_status_t st = a->topic_ops.roll(a->topic_ops.ctx, &t->def, part_no, part->seg, &fresh);

	if (st == RR_OK) {
		part->seg = fresh;
	}

	return st;
}

/* Write the messages of one partition. Skip the ones the segment already holds. */
static rr_status_t write_run(rr_apply_t *a, const uint8_t *payload, size_t payload_len,
                             uint64_t commit_ts_us, size_t first, size_t end)
{
	apply_topic_t *topic = &a->topics[a->slots[first].topic_idx];
	apply_part_t *part = &topic->parts[a->slots[first].part];
	size_t len = end - first;

	for (size_t i = 0; i < len; i++) {
		rr_status_t st =
		    fill_view(payload, payload_len, commit_ts_us, &a->slots[first + i], &a->views[i]);

		if (st != RR_OK) {
			return st;
		}
	}

	uint64_t base = part->next_offset;
	uint64_t have = rr_segment_next_offset(part->seg);

	if (have < base) {
		return RR_ERR_CORRUPT;
	}

	size_t skip = have - base < len ? (size_t) (have - base) : len;

	if (skip < len) {
		rr_offset_t last;
		rr_segment_t *before = part->seg;
		rr_status_t st = roll_if_full(a, topic, a->slots[first].part, part);

		if (st == RR_OK && part->seg != before) {
			rr_apply_seal_ids(a, topic, a->slots[first].part, before, a->slots[first].seq);
		}

		if (st == RR_OK) {
			st = rr_segment_append_batch(part->seg, a->segment_buf, a->views + skip, len - skip,
			                             &last);
		}

		if (st != RR_OK) {
			return st;
		}

		if (last != base + len - 1) {
			return RR_ERR_CORRUPT;
		}

		if (a->writeback_bytes != 0 &&
		    rr_segment_writeback_pending(part->seg) >= a->writeback_bytes) {
			st = rr_segment_writeback(part->seg);

			if (st != RR_OK) {
				return st;
			}
		}
	}

	part->next_offset = base + len;
	return RR_OK;
}

rr_status_t rr_apply_messages(rr_apply_t *a, const uint8_t *payload, size_t len, rr_txn_reader_t *r,
                              uint64_t commit_ts_us, uint64_t owner, uint32_t *dropped)
{
	uint32_t kept = 0;

	*dropped = 0;

	if (commit_ts_us > a->last_commit_ts_us) {
		a->last_commit_ts_us = commit_ts_us;
	}

	if (r->msg_count == 0) {
		return RR_OK;
	}

	rr_status_t st = rr_apply_scratch_reserve(a, r->msg_count);

	if (st != RR_OK) {
		return st;
	}

	st = assign(a, *r, owner, &kept, dropped);

	if (st == RR_ERR_NOT_FOUND) {
		RR_LOG_WARN("a transaction names a dropped topic and is ignored (commit time = %llu)",
		            (unsigned long long) commit_ts_us);
		return RR_OK;
	}

	if (st != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	if (kept == 0) {
		return RR_OK;
	}

	qsort(a->slots, kept, sizeof(a->slots[0]), slot_cmp);

	size_t first = 0;

	while (first < kept) {
		size_t end = first + 1;

		while (end < kept && a->slots[end].topic_idx == a->slots[first].topic_idx &&
		       a->slots[end].part == a->slots[first].part) {
			end++;
		}

		st = write_run(a, payload, len, commit_ts_us, first, end);

		if (st != RR_OK) {
			return st;
		}

		first = end;
	}

	/* The slots are sorted by topic: publish each topic once, after all its writes. */
	for (size_t i = 0; i < kept; i++) {
		if (i + 1 == kept || a->slots[i + 1].topic_idx != a->slots[i].topic_idx) {
			apply_topic_t *t = &a->topics[a->slots[i].topic_idx];

			atomic_store_explicit(&t->marks->visible, t->next_seq, memory_order_release);
			a->visible_epoch++;
		}
	}

	return RR_OK;
}

static rr_status_t apply_commit(rr_apply_t *a, const rr_txlog_entry_t *e, uint32_t *messages)
{
	rr_txn_reader_t r;

	if (rr_txn_reader_open(e->payload, e->payload_len, &r) != RR_OK || r.decision) {
		return RR_ERR_CORRUPT;
	}

	uint32_t dropped = 0;
	rr_status_t st =
	    rr_apply_messages(a, e->payload, e->payload_len, &r, r.commit_ts_us, 0, &dropped);

	*messages = (uint32_t) r.msg_count - dropped;

	if (st == RR_OK) {
		st = rr_apply_result_add(a, e->index, dropped, false, 0);
	}

	return st;
}

static bool is_decision(const rr_txlog_entry_t *e)
{
	return e->payload_len >= 2 && e->payload[1] == RR_TXN_FLAG_DECISION;
}

rr_status_t rr_apply_entry(rr_apply_t *a, const rr_txlog_entry_t *e)
{
	if (a->broken) {
		return RR_ERR_IO;
	}

	if (e->index <= a->applied_index) {
		return RR_OK;
	}

	if (e->index != a->applied_index + 1) {
		return RR_ERR_INVALID;
	}

	if (e->kind == RR_TXLOG_COMMIT || e->kind == RR_TXLOG_TOPIC_CREATE || e->kind == RR_TXLOG_ACL ||
	    e->kind == RR_TXLOG_PREPARE || e->kind == RR_TXLOG_ABORT || e->kind == RR_TXLOG_CURSOR ||
	    e->kind == RR_TXLOG_LEASE || e->kind == RR_TXLOG_DETACH || e->kind == RR_TXLOG_TOPIC_DROP ||
	    e->kind == RR_TXLOG_TOPIC_ALTER || e->kind == RR_TXLOG_TOPIC_EXT ||
	    e->kind == RR_TXLOG_EXT_FILE || e->kind == RR_TXLOG_TOPIC_ATTACH ||
	    e->kind == RR_TXLOG_TOPIC_DETACH) {
		rr_status_t st = RR_OK;
		uint32_t messages = 0;
		bool hooks = !a->topic_ops.definitions_only;
		uint64_t start_us = hooks && rr_hooks_active() ? rr_hooks_now_us() : 0;

		a->entry_refused = RR_OK;

		if (e->kind == RR_TXLOG_COMMIT && !is_decision(e)) {
			st = apply_commit(a, e, &messages);
		} else if (e->kind == RR_TXLOG_COMMIT || e->kind == RR_TXLOG_ABORT) {
			st = rr_apply_decision_entry(a, e);
		} else if (e->kind == RR_TXLOG_PREPARE) {
			st = rr_apply_prepare_entry(a, e);
		} else if (e->kind == RR_TXLOG_TOPIC_CREATE) {
			st = rr_apply_topic_create(a, e);
		} else if (e->kind == RR_TXLOG_CURSOR) {
			st = rr_apply_cursor_entry(a, e);
		} else if (e->kind == RR_TXLOG_LEASE) {
			st = rr_apply_lease_entry(a, e);
		} else if (e->kind == RR_TXLOG_DETACH) {
			st = rr_apply_detach_entry(a, e);
		} else if (e->kind == RR_TXLOG_TOPIC_ATTACH) {
			st = rr_apply_attach_entry(a, e);
		} else if (e->kind == RR_TXLOG_TOPIC_DROP || e->kind == RR_TXLOG_TOPIC_DETACH) {
			st = rr_apply_drop_entry(a, e);
		} else if (e->kind == RR_TXLOG_TOPIC_ALTER) {
			st = rr_apply_alter_entry(a, e);
		} else if (e->kind == RR_TXLOG_TOPIC_EXT) {
			st = rr_apply_ext_entry(a, e);
		} else if (e->kind == RR_TXLOG_EXT_FILE) {
			st = rr_apply_extfile_entry(a, e);
		} else {
			st = rr_apply_acl_entry(a, e);
		}

		if (start_us != 0) {
			rr_ext_apply_event_t ev = {0};

			ev.size = (uint32_t) sizeof(ev);
			ev.kind = (uint32_t) e->kind;
			ev.messages = messages;
			ev.payload_bytes = (uint32_t) e->payload_len;
			ev.index = e->index;
			ev.term = e->term;
			ev.start_us = start_us;
			ev.group_id = a->ext_group_id;
			ev.group_role = a->ext_role;
			rr_hooks_after_apply(&ev, st == RR_OK ? 0 : 1);
		}

		if (st == RR_OK && hooks &&
		    (e->kind == RR_TXLOG_TOPIC_CREATE || e->kind == RR_TXLOG_TOPIC_DROP ||
		     e->kind == RR_TXLOG_TOPIC_EXT || e->kind == RR_TXLOG_TOPIC_ATTACH ||
		     e->kind == RR_TXLOG_TOPIC_DETACH)) {
			rr_apply_ext_check(a);
		}

		if (st != RR_OK) {
			RR_LOG_ERROR("apply of log index %llu failed, status %d, apply stopped",
			             (unsigned long long) e->index, (int) st);
			a->broken = true;
			return st;
		}
	} else if (e->kind == RR_TXLOG_SETTING) {
		rr_setting_change_t change;

		/* The server applies the value: the settings live in the checkpoint file, not here. */
		if (rr_setting_decode(e->payload, e->payload_len, &change) != RR_OK) {
			RR_LOG_ERROR("apply of log index %llu failed: the setting entry is not valid, apply "
			             "stopped",
			             (unsigned long long) e->index);
			a->broken = true;
			return RR_ERR_CORRUPT;
		}
	} else if (e->kind == RR_TXLOG_CONFIG || e->kind == RR_TXLOG_GROUP_SET ||
	           e->kind == RR_TXLOG_FOUNDING_LIST) {
		rr_status_t st = e->kind == RR_TXLOG_CONFIG      ? rr_apply_members_config_entry(a, e)
		                 : e->kind == RR_TXLOG_GROUP_SET ? rr_apply_group_set_entry(a, e)
		                                                 : rr_apply_members_founding_entry(a, e);

		if (st != RR_OK) {
			RR_LOG_ERROR("apply of log index %llu failed, status %d, apply stopped",
			             (unsigned long long) e->index, (int) st);
			a->broken = true;
			return st;
		}
	} else if (e->kind != RR_TXLOG_NOOP) {
		return RR_ERR_UNIMPL;
	}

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

bool rr_apply_watch_result(const rr_apply_t *a, rr_status_t *status)
{
	*status = a->watch_result;
	return a->watch_done;
}
