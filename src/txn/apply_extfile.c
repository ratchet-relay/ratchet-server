/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <stdint.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/format/extfile_payload.h"
#include "txn_apply_internal.h"

/* The file changes only when its stored version is the expected one. A write adds 1 to it. */
rr_status_t rr_apply_extfile_entry(rr_apply_t *a, const rr_txlog_entry_t *e)
{
	rr_extfile_change_t c;
	const rr_apply_topic_ops_t *ops = &a->topic_ops;

	if (rr_extfile_change_decode(e->payload, e->payload_len, &c) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	if (ops->file_version == NULL || ops->file_write == NULL || ops->file_remove == NULL) {
		RR_LOG_INFO("extension file at log index %llu is not stored: no file ops (extension = %s)",
		            (unsigned long long) e->index, c.ext);
		return RR_OK;
	}

	uint32_t version = 0;
	rr_status_t st = ops->file_version(ops->ctx, c.ext, c.name, &version);

	if (st != RR_OK) {
		return st;
	}

	if (version != c.expected_version) {
		RR_LOG_WARN("extension file at log index %llu ignored: file version %u is not %u "
		            "(extension = %s, file = %s)",
		            (unsigned long long) e->index, (unsigned) version,
		            (unsigned) c.expected_version, c.ext, c.name);
		a->entry_refused = RR_ERR_CONFLICT;
		return RR_OK;
	}

	if (c.op == RR_EXTFILE_OP_REMOVE) {
		if (version == 0) {
			RR_LOG_INFO("extension file at log index %llu is not there (extension = %s, file = %s)",
			            (unsigned long long) e->index, c.ext, c.name);
			return RR_OK;
		}

		st = ops->file_remove(ops->ctx, c.ext, c.name);
	} else if (version == UINT32_MAX) {
		RR_LOG_WARN("extension file at log index %llu ignored: no version left (extension = %s, "
		            "file = %s)",
		            (unsigned long long) e->index, c.ext, c.name);
		a->entry_refused = RR_ERR_LIMIT;
		return RR_OK;
	} else {
		st = ops->file_write(ops->ctx, c.ext, c.name, version + 1u, c.data, c.len);
	}

	if (st != RR_OK) {
		return st;
	}

	bool removed = c.op == RR_EXTFILE_OP_REMOVE;
	uint32_t now = version + 1u;

	RR_LOG_INFO("extension file %s at log index %llu (extension = %s, file = %s, version = %u)",
	            removed ? "removed" : "changed", (unsigned long long) e->index, c.ext, c.name,
	            (unsigned) now);

	rr_ext_file_change_event_t ev = {
	    .version = now,
	    .removed = removed ? 1u : 0u,
	    .data_bytes = removed ? 0u : (uint32_t) c.len,
	    .data = removed || c.len == 0 ? NULL : c.data,
	    .ext = c.ext,
	    .name = c.name,
	    .group_id = a->ext_group_id,
	    .group_role = a->ext_role,
	};
	int code = rr_hooks_on_file_changed(&ev);

	if (code != 0) {
		RR_LOG_WARN("extension file hook failed with code %d (extension = %s, file = %s)", code,
		            c.ext, c.name);
	}

	return RR_OK;
}
