/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/format/ext_payload.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/server/server.h"
#include "server_state_internal.h"

_Static_assert(RR_SERVER_TOPIC_EXTS_MAX == RR_TOPIC_EXTS_MAX, "the server limit matches the entry");

static bool ext_pending(const struct rr_server *srv, uint32_t topic_id)
{
	return srv->ext_topic_id == topic_id &&
	       srv->ext_index > rr_consensus_applied_index(srv->cluster.consensus);
}

rr_status_t rr_server_ext_row(const char *name, rr_topic_ext_t *out)
{
	bool hooks = false;

	if (name == NULL || !rr_ext_name_valid(name) || strlen(name) >= sizeof(out->name)) {
		return RR_ERR_INVALID;
	}

	if (!rr_hooks_ext_loaded(name, &hooks)) {
		return RR_ERR_EXT_MISSING;
	}

	memset(out, 0, sizeof(*out));
	memcpy(out->name, name, strlen(name));
	out->flags = hooks ? RR_TOPIC_EXT_APPLY_HOOKS : 0;
	return RR_OK;
}

_Static_assert(RR_TOPIC_EXTS_MAX <= 32, "the disabled extensions fit a 32-bit mask");

static bool in_list(const char *const *list, size_t count, const char *name)
{
	for (size_t i = 0; i < count; i++) {
		if (list[i] != NULL && strcmp(list[i], name) == 0) {
			return true;
		}
	}

	return false;
}

static int find_name(const rr_topic_def_t *def, const char *name)
{
	for (uint32_t i = 0; i < def->ext_count; i++) {
		if (strcmp(def->exts[i].name, name) == 0) {
			return (int) i;
		}
	}

	return -1;
}

/* Build the new set into change and fill the impact. Nothing is proposed. */
static rr_status_t check(rr_server_t *srv, const rr_server_ext_spec_t *spec,
                         rr_ext_change_t *change, rr_server_ext_impact_t *out)
{
	if (!rr_consensus_is_leader(srv->cluster.consensus)) {
		return RR_ERR_DENIED;
	}

	if (spec == NULL || spec->name == NULL || !rr_topic_name_valid(spec->name) ||
	    spec->enable_count > RR_SERVER_TOPIC_EXTS_MAX ||
	    spec->disable_count > RR_SERVER_TOPIC_EXTS_MAX) {
		return RR_ERR_INVALID;
	}

	if (!rr_srvtopic_table_ready(srv)) {
		return RR_ERR_TIMEOUT;
	}

	rr_apply_t *a = srv->cluster.replay.apply;
	rr_topic_def_t def;
	uint32_t topic_id = 0;

	if (rr_apply_find_topic_name(a, spec->name, &topic_id) != RR_OK ||
	    rr_apply_topic_def(a, topic_id, &def) != RR_OK) {
		return RR_ERR_NOT_FOUND;
	}

	if (def.ext_count > RR_TOPIC_EXTS_MAX) {
		RR_LOG_ERROR("topic %u lists %u extensions, more than the %u a topic can have", topic_id,
		             def.ext_count, (unsigned) RR_TOPIC_EXTS_MAX);
		return RR_ERR_CORRUPT;
	}

	for (size_t i = 0; i < spec->enable_count; i++) {
		if (spec->enable[i] == NULL || !rr_ext_name_valid(spec->enable[i]) ||
		    in_list(spec->disable, spec->disable_count, spec->enable[i])) {
			return RR_ERR_INVALID;
		}
	}

	if (rr_srvtopic_drop_pending(srv, topic_id) || ext_pending(srv, topic_id)) {
		return RR_ERR_TIMEOUT;
	}

	if (def.ext_version != spec->expected_version) {
		return RR_ERR_CONFLICT;
	}

	memset(change, 0, sizeof(*change));
	change->topic_id = topic_id;
	change->expected_version = def.ext_version;
	memcpy(change->topic_name, def.name, strlen(def.name));
	memset(out, 0, sizeof(*out));
	out->topic_id = topic_id;
	out->ext_version = def.ext_version;

	uint32_t drop = 0; /* bit i: def.exts[i] is disabled */

	for (size_t i = 0; i < spec->disable_count; i++) {
		int at = spec->disable[i] == NULL ? -1 : find_name(&def, spec->disable[i]);

		if (at < 0) {
			return RR_ERR_NOT_FOUND;
		}

		drop |= 1u << (unsigned) at;
	}

	for (uint32_t i = 0; i < def.ext_count; i++) {
		if ((drop >> i) & 1u) {
			out->removed++;
			continue;
		}

		rr_ext_row_t *r = &change->rows[change->count++];

		r->ext = def.exts[i];
		r->ext.flags |= RR_TOPIC_EXT_KEEP_BLOB;
	}

	const char *added[RR_SERVER_TOPIC_EXTS_MAX];

	for (size_t i = 0; i < spec->enable_count; i++) {
		if (find_name(&def, spec->enable[i]) >= 0) {
			continue;
		}

		if (change->count >= RR_TOPIC_EXTS_MAX) {
			return RR_ERR_LIMIT;
		}

		rr_ext_row_t *r = &change->rows[change->count];
		rr_status_t st = rr_server_ext_row(spec->enable[i], &r->ext);

		if (st != RR_OK) {
			return st;
		}

		added[out->added] = spec->enable[i];
		change->count++;
		out->added++;
	}

	if (out->added != 0) {
		rr_status_t st = rr_srvextl_precheck(srv, added, out->added, spec->force);

		if (st != RR_OK) {
			return st;
		}
	}

	out->count = (uint32_t) change->count;
	return RR_OK;
}

rr_status_t rr_server_topic_ext_impact(rr_server_t *srv, const rr_server_ext_spec_t *spec,
                                       rr_server_ext_impact_t *out)
{
	rr_ext_change_t change;

	return check(srv, spec, &change, out);
}

static rr_status_t fill_payload(void *ctx, uint8_t *out, size_t len)
{
	size_t written = 0;
	rr_status_t st = rr_ext_change_encode(ctx, out, &written);

	return st == RR_OK && written != len ? RR_ERR_INVALID : st;
}

rr_status_t rr_server_topic_ext(rr_server_t *srv, const rr_server_ext_spec_t *spec, uint64_t *index)
{
	rr_ext_change_t change;
	rr_server_ext_impact_t impact;
	rr_status_t st = check(srv, spec, &change, &impact);

	*index = 0;

	if (st != RR_OK) {
		return st;
	}

	if (impact.added == 0 && impact.removed == 0) {
		return RR_OK;
	}

	if (rr_server_queue_room(srv) == 0) {
		return RR_ERR_NOMEM;
	}

	size_t size = rr_ext_change_size(&change);

	if (size == 0) {
		return RR_ERR_INVALID;
	}

	st = rr_consensus_propose(srv->cluster.consensus, RR_TXLOG_TOPIC_EXT, size, fill_payload,
	                          &change, index);

	if (st != RR_OK) {
		*index = 0;
		return st;
	}

	srv->ext_index = *index;
	srv->ext_topic_id = impact.topic_id;
	return RR_OK;
}

_Static_assert(RR_EXT_BLOB_PROPOSE_MAX == RR_EXT_BLOB_MAX_BYTES, "the host cap matches the entry");

rr_status_t rr_server_topic_ext_blob(struct rr_server *srv, const char *ext, const char *topic,
                                     uint32_t expected_version, const uint8_t *blob, size_t len,
                                     uint64_t *index, uint32_t *topic_id)
{
	rr_ext_change_t change;
	rr_topic_def_t def;
	uint32_t id = 0;

	*index = 0;

	if (!rr_consensus_is_leader(srv->cluster.consensus)) {
		return RR_ERR_DENIED;
	}

	if (ext == NULL || topic == NULL || !rr_topic_name_valid(topic) || (len != 0 && blob == NULL)) {
		return RR_ERR_INVALID;
	}

	if (len > RR_EXT_BLOB_MAX_BYTES) {
		return RR_ERR_LIMIT;
	}

	if (!rr_srvtopic_table_ready(srv)) {
		return RR_ERR_TIMEOUT;
	}

	if (rr_apply_find_topic_name(srv->cluster.replay.apply, topic, &id) != RR_OK ||
	    rr_apply_topic_def(srv->cluster.replay.apply, id, &def) != RR_OK) {
		return RR_ERR_NOT_FOUND;
	}

	if (rr_srvtopic_drop_pending(srv, id) || ext_pending(srv, id)) {
		return RR_ERR_TIMEOUT;
	}

	int at = find_name(&def, ext);

	if (at < 0) {
		return RR_ERR_EXT_MISSING;
	}

	if (def.ext_version != expected_version) {
		return RR_ERR_CONFLICT;
	}

	memset(&change, 0, sizeof(change));
	change.topic_id = id;
	change.expected_version = def.ext_version;
	memcpy(change.topic_name, def.name, strlen(def.name));

	for (uint32_t i = 0; i < def.ext_count; i++) {
		rr_ext_row_t *r = &change.rows[change.count++];

		r->ext = def.exts[i];

		if ((int) i == at) {
			r->blob = blob;
			r->blob_len = (uint32_t) len;
		} else {
			r->ext.flags |= RR_TOPIC_EXT_KEEP_BLOB;
		}
	}

	if (rr_server_queue_room(srv) == 0) {
		return RR_ERR_NOMEM;
	}

	size_t size = rr_ext_change_size(&change);

	if (size == 0) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_consensus_propose(srv->cluster.consensus, RR_TXLOG_TOPIC_EXT, size,
	                                      fill_payload, &change, index);

	if (st != RR_OK) {
		*index = 0;
		return st;
	}

	srv->ext_index = *index;
	srv->ext_topic_id = id;
	*topic_id = id;
	return RR_OK;
}
