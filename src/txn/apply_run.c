/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/format/block.h"
#include "ratchet/format/file_header.h"
#include "ratchet/storage/segment.h"
#include "txn_writer_internal.h"

/* The bytes that rr_segment_append_batch writes for these records: the same block packing. */
static uint64_t project_bytes(const apply_slot_t *s, size_t n, bool encrypted)
{
	const size_t cap = RR_SEGMENT_BLOCK_DEFAULT_BYTES - RR_BLOCK_CRC_BYTES;
	const uint64_t frame =
	    RR_BLOCK_HEADER_BYTES + RR_BLOCK_CRC_BYTES + (encrypted ? RR_AEAD_TAG_BYTES : 0u);
	uint64_t total = 0;
	size_t used = 0;

	for (size_t i = 0; i < n; i++) {
		if (used != 0 && used + s[i].rec_bytes > cap) {
			total += frame + used;
			used = 0;
		}

		used += s[i].rec_bytes;
	}

	return used != 0 ? total + frame + used : total;
}

/*
 * A full file rolls unless the index job of its last sealed file still runs: wait for it a moment,
 * then let the file grow.
 */
static bool may_roll(rr_apply_t *a, const apply_topic_t *t, uint32_t part_no, apply_part_t *part)
{
	if (part->pending != NULL && a->topic_ops.seal_wait != NULL) {
		a->topic_ops.seal_wait(a->topic_ops.ctx, &t->def, part_no);
	}

	if (part->pending == NULL) {
		return true;
	}

	if (!part->grow_warned) {
		RR_LOG_WARN("a partition file grows past segment_bytes: the index of its last sealed "
		            "file failed or stalls (topic_id = %u, partition = %u, segment_bytes = %llu)",
		            (unsigned) t->id, (unsigned) part_no,
		            (unsigned long long) t->def.segment_bytes);
		part->grow_warned = true;
	}

	return false;
}

void rr_apply_run_make(rr_apply_t *a, const uint8_t *payload, size_t len, uint64_t commit_ts_us,
                       size_t first, size_t end, uint64_t ticket, apply_run_t *run)
{
	const apply_slot_t *s = &a->slots[first];
	apply_topic_t *t = &a->topics[s->topic_idx];
	apply_part_t *part = &t->parts[s->part];
	size_t count = end - first;

	memset(run, 0, sizeof(*run));
	run->payload = payload;
	run->payload_len = len;
	run->count = count;
	run->commit_ts_us = commit_ts_us;
	run->base = part->next_offset;
	run->ticket = ticket;
	run->topic_idx = s->topic_idx;
	run->part = s->part;
	run->group_role = a->ext_role;
	part->next_offset += count;

	if (!t->has_def) {
		return;
	}

	uint64_t held = part->file_next > run->base ? part->file_next - run->base : 0;
	size_t skip = held < count ? (size_t) held : count;

	if (skip == count) {
		return;
	}

	bool full = a->topic_ops.roll != NULL && part->file_bytes >= t->def.segment_bytes &&
	            part->file_bytes != RR_FILE_HEADER_BYTES;

	/* seal_ids takes one sealed file at a time: the roll before this one must be reported. */
	if (full && part->roll_queued && rr_apply_writer_drain_part(a, t->id, s->part) != RR_OK) {
		return; /* the apply is broken: rr_apply_messages stops */
	}

	if (full && may_roll(a, t, s->part, part)) {
		run->roll = true;
		part->roll_queued = true;
		part->file_bytes = RR_FILE_HEADER_BYTES;
	}

	part->file_bytes += project_bytes(s + skip, count - skip, t->def.encrypted != 0);
	part->file_next = part->next_offset;
	run->end_bytes = part->file_bytes;
}

static rr_status_t fill_view(const uint8_t *payload, size_t len, uint64_t commit_ts_us,
                             const apply_slot_t *s, rr_message_view_t *v)
{
	rr_record_t rec;
	size_t used;
	size_t start = (size_t) s->pos + RR_TXN_MSG_PREFIX_BYTES;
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

/* Start the next file of the partition. The hook runs here, on the thread that rolls. */
static rr_status_t roll(const apply_run_t *run, rr_segment_t **seg, const rr_topic_def_t *def,
                        const apply_wenv_t *env, rr_segment_t **sealed, rr_segment_t **fresh)
{
	rr_ext_roll_event_t ev = {0};

	ev.size = (uint32_t) sizeof(ev);
	ev.topic_id = def->topic_id;
	ev.partition = run->part;
	ev.base_offset = rr_segment_next_offset(*seg);
	ev.closed_bytes = rr_segment_size_bytes(*seg);
	ev.start_us = rr_hooks_active() ? rr_hooks_now_us() : 0;
	ev.group_id = env->group_id;
	ev.group_role = ev.start_us != 0 ? run->group_role : 0u;

	rr_segment_t *next = NULL;
	rr_status_t st = env->roll(env->ctx, def, run->part, *seg, &next);

	if (ev.start_us != 0) {
		rr_hooks_after_roll(&ev, st == RR_OK ? 0 : 1, rr_apply_ext_mask(def));
	}

	if (st == RR_OK) {
		*sealed = *seg;
		*seg = next;
		*fresh = next;
	}

	return st;
}

rr_status_t rr_apply_run_exec(const apply_run_t *run, const apply_slot_t *slots, rr_segment_t **seg,
                              const rr_topic_def_t *def, rr_message_view_t *views,
                              uint8_t *segment_buf, const apply_wenv_t *env, rr_segment_t **sealed,
                              rr_segment_t **fresh)
{
	*sealed = NULL;
	*fresh = NULL;

	for (size_t i = 0; i < run->count; i++) {
		rr_status_t st =
		    fill_view(run->payload, run->payload_len, run->commit_ts_us, &slots[i], &views[i]);

		if (st != RR_OK) {
			return st;
		}
	}

	uint64_t have = rr_segment_next_offset(*seg);

	if (have < run->base) {
		return RR_ERR_CORRUPT;
	}

	size_t skip = have - run->base < run->count ? (size_t) (have - run->base) : run->count;

	if (skip == run->count) {
		return RR_OK;
	}

	rr_status_t st = run->roll ? roll(run, seg, def, env, sealed, fresh) : RR_OK;

	if (st != RR_OK) {
		return st;
	}

	rr_offset_t last;

	st = rr_segment_append_batch(*seg, segment_buf, views + skip, run->count - skip, &last);

	if (st != RR_OK) {
		return st;
	}

	if (last != run->base + run->count - 1) {
		return RR_ERR_CORRUPT;
	}

	if (run->end_bytes != 0 && rr_segment_size_bytes(*seg) != run->end_bytes) {
		RR_LOG_ERROR("a partition file does not have the size the apply projected (topic_id = %u, "
		             "partition = %u, bytes = %llu, projected = %llu)",
		             (unsigned) def->topic_id, (unsigned) run->part,
		             (unsigned long long) rr_segment_size_bytes(*seg),
		             (unsigned long long) run->end_bytes);
		return RR_ERR_CORRUPT;
	}

	if (env->writeback_bytes != 0 && rr_segment_writeback_pending(*seg) >= env->writeback_bytes) {
		st = rr_segment_writeback(*seg);
	}

	return st;
}
