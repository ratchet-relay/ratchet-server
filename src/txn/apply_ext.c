/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/format/ext_payload.h"
#include "txn_writer_internal.h"

static bool in_rows(const rr_ext_change_t *c, const char *name)
{
	for (size_t i = 0; i < c->count; i++) {
		if (strcmp(c->rows[i].ext.name, name) == 0) {
			return true;
		}
	}

	return false;
}

/* True when the new set differs from the old one in a name or a flag, or a row brings a blob. */
static bool differs(const rr_topic_def_t *def, const rr_ext_change_t *c)
{
	if (def->ext_count != c->count) {
		return true;
	}

	for (size_t i = 0; i < c->count; i++) {
		const rr_ext_row_t *r = &c->rows[i];

		if ((r->ext.flags & RR_TOPIC_EXT_KEEP_BLOB) == 0 ||
		    strcmp(def->exts[i].name, r->ext.name) != 0 ||
		    def->exts[i].flags != (r->ext.flags & RR_TOPIC_EXT_APPLY_HOOKS)) {
			return true;
		}
	}

	return false;
}

int rr_apply_ext_notify(const rr_apply_t *a, const rr_topic_def_t *def, uint32_t old_version,
                        const char *ext, bool was, bool now, bool blob_changed, const uint8_t *blob,
                        size_t blob_len)
{
	if (!rr_hooks_active()) {
		return 0;
	}

	rr_ext_topic_change_event_t ev = {0};

	ev.topic_id = def->topic_id;
	ev.old_version = old_version;
	ev.new_version = def->ext_version;
	ev.was_enabled = was ? 1u : 0u;
	ev.now_enabled = now ? 1u : 0u;
	ev.blob_changed = blob_changed ? 1u : 0u;
	ev.blob_bytes = (uint32_t) blob_len;
	ev.blob = blob_len != 0 ? blob : NULL;
	ev.topic = def->name;
	ev.ext = ext;
	ev.group_id = a->ext_group_id;
	ev.group_role = a->ext_role;

	int code = rr_hooks_on_topic_ext_changed(&ev);

	if (code != 0) {
		RR_LOG_WARN(
		    "an extension failed on a topic change, status %d (topic_id = %u, extension = %s)",
		    code, (unsigned) def->topic_id, ext);
	}

	return code;
}

/* The old failures of the extensions that were not told, found by name: positions move. */
static uint8_t carry_failures(const rr_topic_def_t *next, const rr_topic_ext_t *old_exts,
                              size_t old_count, uint8_t old_mask, uint8_t told)
{
	uint8_t mask = 0;

	for (size_t i = 0; i < next->ext_count; i++) {
		if ((told & (1u << i)) != 0) {
			continue;
		}

		for (size_t j = 0; j < old_count; j++) {
			if (strcmp(old_exts[j].name, next->exts[i].name) == 0 && (old_mask & (1u << j)) != 0) {
				mask |= (uint8_t) (1u << i);
			}
		}
	}

	return mask;
}

void rr_apply_ext_failed_store(rr_apply_t *a, uint32_t topic_id, uint8_t mask)
{
	size_t i = rr_apply_find_topic(a, topic_id);

	if (i == SIZE_MAX) {
		return;
	}

	uint8_t old = atomic_exchange_explicit(&a->topics[i].ext_failed, mask, memory_order_release);

	if (old != 0 && mask == 0) {
		RR_LOG_INFO("every extension of the topic works again: publishes are open on this node "
		            "(topic_id = %u)",
		            (unsigned) topic_id);
	}
}

bool rr_apply_topic_closed(const rr_apply_t *a, uint32_t topic_id)
{
	size_t i = rr_apply_find_topic(a, topic_id);

	return i != SIZE_MAX &&
	       atomic_load_explicit(&a->topics[i].ext_failed, memory_order_acquire) != 0;
}

static const rr_topic_ext_t *find_ext(const rr_topic_ext_t *exts, size_t count, const char *name)
{
	for (size_t i = 0; i < count; i++) {
		if (strcmp(exts[i].name, name) == 0) {
			return &exts[i];
		}
	}

	return NULL;
}

/*
 * Every extension that was enabled, disabled, given a blob or got other flags gets one call. The
 * result is the mask of failures of the new set: a bit for each extension whose call failed, and
 * the old bit of each extension that was not called.
 */
static uint8_t notify_change(const rr_apply_t *a, const rr_topic_def_t *def,
                             const rr_topic_ext_t *old_exts, size_t old_count, uint32_t old_version,
                             uint8_t old_mask, const rr_ext_change_t *c)
{
	uint8_t told = 0;
	uint8_t failed = 0;

	for (size_t i = 0; i < c->count; i++) {
		const rr_ext_row_t *r = &c->rows[i];
		const rr_topic_ext_t *o = find_ext(old_exts, old_count, r->ext.name);
		bool blob_changed = (r->ext.flags & RR_TOPIC_EXT_KEEP_BLOB) == 0;

		if (o == NULL || blob_changed || o->flags != (r->ext.flags & RR_TOPIC_EXT_APPLY_HOOKS)) {
			told |= (uint8_t) (1u << i);

			if (rr_apply_ext_notify(a, def, old_version, r->ext.name, o != NULL, true, blob_changed,
			                        blob_changed ? r->blob : NULL,
			                        blob_changed ? r->blob_len : 0) != 0) {
				failed |= (uint8_t) (1u << i);
			}
		}
	}

	for (size_t i = 0; i < old_count; i++) {
		if (!in_rows(c, old_exts[i].name)) {
			rr_apply_ext_notify(a, def, old_version, old_exts[i].name, true, false, false, NULL, 0);
		}
	}

	return (uint8_t) (failed | carry_failures(def, old_exts, old_count, old_mask, told));
}

rr_status_t rr_apply_ext_entry(rr_apply_t *a, const rr_txlog_entry_t *e)
{
	rr_ext_change_t c;

	if (rr_ext_change_decode(e->payload, e->payload_len, &c) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	size_t ti = rr_apply_find_topic(a, c.topic_id);

	if (ti == SIZE_MAX || !a->topics[ti].has_def ||
	    strcmp(a->topics[ti].def.name, c.topic_name) != 0) {
		RR_LOG_WARN("topic extensions at log index %llu ignored: unknown topic or another name "
		            "(topic_id = %u)",
		            (unsigned long long) e->index, (unsigned) c.topic_id);
		a->entry_refused = RR_ERR_NOT_FOUND;
		return RR_OK;
	}

	rr_topic_def_t *def = &a->topics[ti].def;

	bool follows = !a->topic_ops.definitions_only;

	if (follows ? def->ext_version > c.expected_version : def->ext_version != c.expected_version) {
		RR_LOG_WARN("topic extensions at log index %llu ignored: extension version %u is not %u "
		            "(topic_id = %u)",
		            (unsigned long long) e->index, (unsigned) c.expected_version,
		            (unsigned) def->ext_version, (unsigned) c.topic_id);
		a->entry_refused = RR_ERR_CONFLICT;
		return RR_OK;
	}

	if (!follows && !differs(def, &c)) {
		RR_LOG_INFO("topic extensions at log index %llu change nothing (topic_id = %u)",
		            (unsigned long long) e->index, (unsigned) c.topic_id);
		return RR_OK;
	}

	rr_topic_def_t next = *def;

	next.ext_count = (uint32_t) c.count;
	next.ext_version = c.expected_version + 1u;
	memset(next.exts, 0, sizeof(next.exts));

	for (size_t i = 0; i < c.count; i++) {
		next.exts[i] = c.rows[i].ext;
		next.exts[i].flags = (uint8_t) (c.rows[i].ext.flags & RR_TOPIC_EXT_APPLY_HOOKS);
		next.exts[i].blob_version = next.ext_version;

		if ((c.rows[i].ext.flags & RR_TOPIC_EXT_KEEP_BLOB) != 0) {
			const rr_topic_ext_t *o = find_ext(def->exts, def->ext_count, c.rows[i].ext.name);

			next.exts[i].blob_version = o != NULL ? o->blob_version : 0;
		}
	}

	if (rr_topic_def_check(&next) != RR_OK || next.ext_version == 0) {
		return RR_ERR_CORRUPT;
	}

	const rr_apply_topic_ops_t *ops = &a->topic_ops;

	for (size_t i = 0; i < c.count; i++) {
		const rr_ext_row_t *r = &c.rows[i];

		if ((r->ext.flags & RR_TOPIC_EXT_KEEP_BLOB) == 0 && ops->ext_blob_write != NULL) {
			rr_status_t st = ops->ext_blob_write(ops->ctx, c.topic_id, def->encrypted, r->ext.name,
			                                     r->blob, r->blob_len);

			if (st != RR_OK) {
				return st;
			}
		}
	}

	for (size_t i = 0; i < def->ext_count; i++) {
		if (!in_rows(&c, def->exts[i].name) && ops->ext_blob_remove != NULL) {
			rr_status_t st = ops->ext_blob_remove(ops->ctx, c.topic_id, def->exts[i].name);

			if (st != RR_OK) {
				RR_LOG_WARN("cannot delete the blob of a disabled extension, status %d "
				            "(topic_id = %u, extension = %s)",
				            (int) st, (unsigned) c.topic_id, def->exts[i].name);
			}
		}
	}

	rr_topic_ext_t old_exts[RR_TOPIC_EXTS_MAX];
	const size_t old_count = def->ext_count;
	const uint32_t old_version = def->ext_version;

	memcpy(old_exts, def->exts, sizeof(old_exts));

	*def = next;
	rr_apply_store_set_def(&a->store, &next);
	a->topics_epoch++;

	size_t si = rr_apply_store_find(&a->store, c.topic_id);
	rr_status_t st = si != SIZE_MAX ? rr_apply_writer_table_def(&a->store, &a->store.topics[si])
	                                : RR_ERR_CORRUPT;

	if (st != RR_OK) {
		return st;
	}

	if (follows) {
		uint8_t failed = atomic_load_explicit(&a->topics[ti].ext_failed, memory_order_relaxed);

		failed = notify_change(a, def, old_exts, old_count, old_version, failed, &c);
		rr_apply_ext_failed_store(a, c.topic_id, failed);
	}

	RR_LOG_INFO(
	    "topic extensions changed at log index %llu (topic_id = %u, extension version = %u)",
	    (unsigned long long) e->index, (unsigned) c.topic_id, (unsigned) next.ext_version);
	return RR_OK;
}

uint32_t rr_apply_ext_mask(const rr_topic_def_t *def)
{
	if (!rr_hooks_has_scoped()) {
		return RR_EXT_MASK_ALL;
	}

	uint32_t mask = 0;

	for (uint32_t i = 0; i < def->ext_count; i++) {
		mask |= rr_hooks_ext_bit(def->exts[i].name);
	}

	return mask;
}
