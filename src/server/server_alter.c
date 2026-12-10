/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <string.h>

#include "ratchet/core/topic_name.h"
#include "ratchet/format/alter_payload.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/server/server.h"
#include "server_state_internal.h"

_Static_assert(RR_SERVER_ALTER_RETENTION == RR_ALTER_RETENTION &&
                   RR_SERVER_ALTER_MAX_MESSAGE == RR_ALTER_MAX_MESSAGE &&
                   RR_SERVER_ALTER_SEGMENT == RR_ALTER_SEGMENT,
               "the server mask bits match the entry");

static bool alter_pending(const struct rr_server *srv, uint32_t topic_id)
{
	return srv->alter_topic_id == topic_id &&
	       srv->alter_index > rr_consensus_applied_index(srv->cluster.consensus);
}

/* Check the request against the topic and fill the impact, apart from the retention preview. */
static rr_status_t check(rr_server_t *srv, const rr_server_alter_spec_t *spec, rr_alter_t *alter,
                         rr_topic_def_t *def, rr_server_alter_impact_t *out)
{
	if (spec == NULL || spec->name == NULL || !rr_topic_name_valid(spec->name)) {
		return RR_ERR_INVALID;
	}

	memset(alter, 0, sizeof(*alter));
	alter->expected_version = spec->expected_version;
	alter->mask = spec->mask;

	if ((spec->mask & RR_SERVER_ALTER_MAX_MESSAGE) != 0) {
		alter->max_message_bytes = spec->max_message_bytes;
	}

	if ((spec->mask & RR_SERVER_ALTER_SEGMENT) != 0) {
		alter->segment_bytes = spec->segment_bytes;
	}

	if ((spec->mask & RR_SERVER_ALTER_RETENTION) != 0) {
		alter->retention_ms = spec->retention_ms;
	}

	memcpy(alter->name, spec->name, strlen(spec->name));

	/* A follower answers from the table it applied; only a new leader must catch up first. */
	if (rr_consensus_is_leader(srv->cluster.consensus) && !rr_srvtopic_table_ready(srv)) {
		return RR_ERR_TIMEOUT;
	}

	rr_apply_t *a = srv->cluster.replay.apply;

	if (rr_apply_find_topic_name(a, spec->name, &alter->topic_id) != RR_OK ||
	    rr_apply_topic_def(a, alter->topic_id, def) != RR_OK) {
		return RR_ERR_NOT_FOUND;
	}

	if (rr_alter_check(alter) != RR_OK ||
	    ((spec->mask & RR_SERVER_ALTER_SEGMENT) != 0 &&
	     spec->segment_bytes < srv->cfg.global.segment_bytes_min)) {
		return RR_ERR_INVALID;
	}

	if (rr_srvtopic_drop_pending(srv, alter->topic_id) || alter_pending(srv, alter->topic_id)) {
		return RR_ERR_TIMEOUT;
	}

	if (def->settings_version != spec->expected_version) {
		return RR_ERR_CONFLICT;
	}

	memset(out, 0, sizeof(*out));
	out->topic_id = alter->topic_id;
	out->settings_version = def->settings_version;
	out->old_retention_ms = def->retention_ms;
	out->new_retention_ms = def->retention_ms;
	out->old_max_message_bytes = def->max_message_bytes;
	out->new_max_message_bytes = def->max_message_bytes;
	out->old_segment_bytes = def->segment_bytes;
	out->new_segment_bytes = def->segment_bytes;

	if ((spec->mask & RR_SERVER_ALTER_RETENTION) != 0) {
		out->new_retention_ms = spec->retention_ms;
	}

	if ((spec->mask & RR_SERVER_ALTER_MAX_MESSAGE) != 0) {
		out->new_max_message_bytes = spec->max_message_bytes;
	}

	if ((spec->mask & RR_SERVER_ALTER_SEGMENT) != 0) {
		out->new_segment_bytes = spec->segment_bytes;
	}

	if (out->new_retention_ms != out->old_retention_ms) {
		out->changed |= RR_SERVER_ALTER_RETENTION;

		if (out->new_retention_ms != 0 &&
		    (out->old_retention_ms == 0 || out->new_retention_ms < out->old_retention_ms)) {
			out->reductions |= RR_SERVER_ALTER_RETENTION;
		}
	}

	if (out->new_max_message_bytes != out->old_max_message_bytes) {
		out->changed |= RR_SERVER_ALTER_MAX_MESSAGE;

		if (out->new_max_message_bytes < out->old_max_message_bytes) {
			out->reductions |= RR_SERVER_ALTER_MAX_MESSAGE;
		}
	}

	if (out->new_segment_bytes != out->old_segment_bytes) {
		out->changed |= RR_SERVER_ALTER_SEGMENT;

		if (out->new_segment_bytes < out->old_segment_bytes) {
			out->reductions |= RR_SERVER_ALTER_SEGMENT;
		}
	}

	return RR_OK;
}

rr_status_t rr_server_topic_alter_impact(rr_server_t *srv, const rr_server_alter_spec_t *spec,
                                         rr_server_alter_impact_t *out)
{
	rr_alter_t alter;
	rr_topic_def_t def;
	uint32_t id = 0;
	rr_server_group_t *own =
	    spec != NULL && spec->name != NULL ? rr_srvtopic_group_named(srv, spec->name, &id) : NULL;

	if (own == NULL) {
		own = rr_server_group_find_data(srv, RR_GROUP_DEFAULT_ID);
	}

	if ((own == NULL || !rr_consensus_is_leader(own->consensus)) &&
	    !rr_consensus_is_leader(srv->cluster.consensus)) {
		return RR_ERR_DENIED;
	}

	rr_status_t st = check(srv, spec, &alter, &def, out);

	if (st != RR_OK) {
		return st;
	}

	const rr_apply_t *cl = srv->cluster.replay.apply;
	rr_server_group_t *g = rr_srvtopic_group(srv, alter.topic_id);
	uint32_t group_id = 0;

	if (g == NULL && rr_apply_topic_group(cl, alter.topic_id, &group_id) == RR_OK &&
	    rr_srvmember_elsewhere(srv, group_id)) {
		out->not_hosted = true;
		return RR_OK;
	}

	if ((out->reductions & RR_SERVER_ALTER_RETENTION) == 0) {
		return RR_OK;
	}

	const _Atomic uint64_t *first =
	    g != NULL ? rr_apply_topic_first(g->replay.apply, alter.topic_id) : NULL;
	rr_srvret_preview_t pv;

	/* The topic is not attached to its group on this node yet. */
	if (first == NULL) {
		return RR_ERR_TIMEOUT;
	}

	st = rr_srvret_preview(g, &def, out->new_retention_ms, &pv);

	if (st != RR_OK) {
		return st;
	}

	uint64_t fst = atomic_load_explicit(first, memory_order_acquire);

	out->detach_files = pv.files;
	out->detach_bytes = pv.bytes;
	out->detach_messages = pv.first_seq > fst ? pv.first_seq - fst : 0;
	return RR_OK;
}

static rr_status_t fill_payload(void *ctx, uint8_t *out, size_t len)
{
	size_t written = 0;
	rr_status_t st = rr_alter_encode(ctx, out, &written);

	return st == RR_OK && written != len ? RR_ERR_INVALID : st;
}

rr_status_t rr_server_topic_alter(rr_server_t *srv, const rr_server_alter_spec_t *spec,
                                  uint64_t *index)
{
	rr_alter_t alter;
	rr_topic_def_t def;
	rr_server_alter_impact_t impact;

	*index = 0;

	if (!rr_consensus_is_leader(srv->cluster.consensus)) {
		return RR_ERR_DENIED;
	}

	rr_status_t st = check(srv, spec, &alter, &def, &impact);

	if (st != RR_OK) {
		return st;
	}

	if (impact.changed == 0) {
		return RR_OK;
	}

	if (impact.reductions != 0 && !spec->confirm_reduction) {
		return RR_ERR_CONFIRM;
	}

	if (rr_server_queue_room(srv) == 0) {
		return RR_ERR_NOMEM;
	}

	uint8_t probe[RR_ALTER_PAYLOAD_MAX_BYTES];
	size_t size = 0;

	st = rr_alter_encode(&alter, probe, &size);

	if (st == RR_OK) {
		st = rr_consensus_propose(srv->cluster.consensus, RR_TXLOG_TOPIC_ALTER, size, fill_payload,
		                          &alter, index);
	}

	if (st != RR_OK) {
		*index = 0;
		return st;
	}

	srv->alter_index = *index;
	srv->alter_topic_id = alter.topic_id;
	return RR_OK;
}
