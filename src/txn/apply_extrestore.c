/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "txn_apply_internal.h"

static void restore_topic(rr_apply_t *a, const rr_topic_def_t *def)
{
	const rr_apply_topic_ops_t *ops = &a->topic_ops;
	uint8_t failed = 0;

	for (uint32_t k = 0; k < def->ext_count; k++) {
		uint8_t *blob = NULL;
		size_t len = 0;
		bool hooks = false;
		bool loaded = rr_hooks_ext_loaded(def->exts[k].name, &hooks);
		rr_status_t st = loaded ? ops->ext_blob_read(ops->ctx, def->topic_id, def->encrypted,
		                                             def->exts[k].name, &blob, &len)
		                        : RR_OK;

		if (st == RR_ERR_NOT_FOUND) {
			st = RR_OK;
			blob = NULL;
			len = 0;
		}

		if (st != RR_OK) {
			RR_LOG_ERROR("cannot read the blob of an extension, the topic is closed on this node, "
			             "status %d (topic_id = %u, extension = %s)",
			             (int) st, (unsigned) def->topic_id, def->exts[k].name);
			failed |= (uint8_t) (1u << k);
			continue;
		}

		if (loaded &&
		    rr_apply_ext_notify(a, def, 0, def->exts[k].name, false, true, true, blob, len) != 0) {
			failed |= (uint8_t) (1u << k);
		}

		rr_free(blob);
	}

	rr_apply_ext_failed_store(a, def->topic_id, failed);
}

static void restore(rr_apply_t *a, bool only_closed)
{
	if (a->topic_ops.ext_blob_read == NULL || !rr_hooks_active()) {
		return;
	}

	for (size_t i = 0; i < a->topic_count; i++) {
		if (a->topics[i].has_def && (!only_closed || rr_apply_topic_closed(a, a->topics[i].id))) {
			restore_topic(a, &a->topics[i].def);
		}
	}
}

void rr_apply_ext_restore(rr_apply_t *a)
{
	restore(a, false);
}

void rr_apply_ext_retry(rr_apply_t *a)
{
	restore(a, true);
}
