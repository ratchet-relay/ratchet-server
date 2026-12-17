/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/format/alter_payload.h"
#include "txn_writer_internal.h"

rr_status_t rr_apply_settings(rr_apply_t *a, rr_topic_def_t *def, const rr_topic_def_t *next,
                              uint64_t index)
{
	if (rr_topic_def_check(next) != RR_OK || next->settings_version == 0) {
		return RR_ERR_CORRUPT;
	}

	rr_status_t st = rr_apply_writers_drain(a);

	if (st != RR_OK) {
		return st;
	}

	if (!a->topic_ops.definitions_only && rr_hooks_active()) {
		rr_ext_alter_event_t ev = {0};

		ev.size = (uint32_t) sizeof(ev);
		ev.topic_id = next->topic_id;
		ev.settings_version = next->settings_version;
		ev.changed = (next->retention_ms != def->retention_ms ? 1u : 0u) |
		             (next->max_message_bytes != def->max_message_bytes ? 2u : 0u) |
		             (next->segment_bytes != def->segment_bytes ? 4u : 0u);
		ev.old_retention_ms = def->retention_ms;
		ev.new_retention_ms = next->retention_ms;
		ev.old_max_message_bytes = def->max_message_bytes;
		ev.new_max_message_bytes = next->max_message_bytes;
		ev.old_segment_bytes = def->segment_bytes;
		ev.new_segment_bytes = next->segment_bytes;
		ev.start_us = rr_hooks_now_us();
		ev.group_id = a->ext_group_id;
		ev.group_role = a->ext_role;
		rr_hooks_after_alter(&ev, 0, rr_apply_ext_mask(def));
	}

	*def = *next;
	a->topics_epoch++;
	st = rr_apply_writer_table_set(a, &a->topics[rr_apply_find_topic(a, next->topic_id)]);

	if (st != RR_OK) {
		return st;
	}

	RR_LOG_INFO("topic altered at log index %llu (topic_id = %u, settings version = %u)",
	            (unsigned long long) index, (unsigned) next->topic_id,
	            (unsigned) next->settings_version);
	return RR_OK;
}

rr_status_t rr_apply_alter_entry(rr_apply_t *a, const rr_txlog_entry_t *e)
{
	rr_alter_t alter;

	if (rr_alter_decode(e->payload, e->payload_len, &alter) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	size_t ti = rr_apply_find_topic(a, alter.topic_id);

	if (ti == SIZE_MAX || !a->topics[ti].has_def ||
	    strcmp(a->topics[ti].def.name, alter.name) != 0) {
		RR_LOG_WARN("topic alter at log index %llu ignored: unknown topic or another name "
		            "(topic_id = %u)",
		            (unsigned long long) e->index, (unsigned) alter.topic_id);
		a->entry_refused = RR_ERR_NOT_FOUND;
		return RR_OK;
	}

	rr_topic_def_t *def = &a->topics[ti].def;

	if (def->settings_version != alter.expected_version) {
		RR_LOG_WARN("topic alter at log index %llu ignored: settings version %u is not %u "
		            "(topic_id = %u)",
		            (unsigned long long) e->index, (unsigned) alter.expected_version,
		            (unsigned) def->settings_version, (unsigned) alter.topic_id);
		a->entry_refused = RR_ERR_CONFLICT;
		return RR_OK;
	}

	rr_topic_def_t next = *def;

	if ((alter.mask & RR_ALTER_RETENTION) != 0) {
		next.retention_ms = alter.retention_ms;
	}

	if ((alter.mask & RR_ALTER_MAX_MESSAGE) != 0) {
		next.max_message_bytes = alter.max_message_bytes;
	}

	if ((alter.mask & RR_ALTER_SEGMENT) != 0) {
		next.segment_bytes = alter.segment_bytes;
	}

	if (next.retention_ms == def->retention_ms &&
	    next.max_message_bytes == def->max_message_bytes &&
	    next.segment_bytes == def->segment_bytes) {
		RR_LOG_INFO("topic alter at log index %llu changes nothing (topic_id = %u)",
		            (unsigned long long) e->index, (unsigned) alter.topic_id);
		return RR_OK;
	}

	next.settings_version = def->settings_version + 1u;
	return rr_apply_settings(a, def, &next, e->index);
}
