#include <string.h>

#include "core/log.h"
#include "format/alter_payload.h"
#include "txn_apply_internal.h"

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
		return RR_OK;
	}

	rr_topic_def_t *def = &a->topics[ti].def;

	if (def->settings_version != alter.expected_version) {
		RR_LOG_WARN("topic alter at log index %llu ignored: settings version %u is not %u "
		            "(topic_id = %u)",
		            (unsigned long long) e->index, (unsigned) alter.expected_version,
		            (unsigned) def->settings_version, (unsigned) alter.topic_id);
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

	if (rr_topic_def_check(&next) != RR_OK || next.settings_version == 0) {
		return RR_ERR_CORRUPT;
	}

	*def = next;
	RR_LOG_INFO("topic altered at log index %llu (topic_id = %u, settings version = %u)",
	            (unsigned long long) e->index, (unsigned) alter.topic_id,
	            (unsigned) next.settings_version);
	return RR_OK;
}
