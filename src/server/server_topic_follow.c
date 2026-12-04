#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/format/drop_payload.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/server/server.h"
#include "server_client_internal.h"
#include "server_state_internal.h"

static rr_status_t fill_attach(void *ctx, uint8_t *out, size_t len)
{
	size_t written = 0;
	rr_status_t st = rr_topic_attach_encode(ctx, out, &written);

	return st == RR_OK && written != len ? RR_ERR_INVALID : st;
}

static rr_status_t fill_detach(void *ctx, uint8_t *out, size_t len)
{
	size_t written = 0;
	rr_status_t st = rr_drop_encode(ctx, out, &written);

	return st == RR_OK && written != len ? RR_ERR_INVALID : st;
}

static rr_status_t attach(struct rr_server *srv, rr_topic_def_t *def)
{
	uint8_t probe[RR_TOPIC_ATTACH_MAX_BYTES];
	size_t size = 0;
	rr_status_t st = rr_topic_attach_encode(def, probe, &size);

	if (st == RR_OK) {
		st = rr_consensus_propose(srv->data.consensus, RR_TXLOG_TOPIC_ATTACH, size, fill_attach,
		                          def, &srv->follow_index);
	}

	return st;
}

static rr_status_t detach(struct rr_server *srv, const rr_topic_def_t *def)
{
	uint8_t probe[RR_DROP_PAYLOAD_MAX_BYTES];
	size_t size = 0;
	rr_drop_t d = {.topic_id = def->topic_id};

	memcpy(d.name, def->name, sizeof(d.name));

	rr_status_t st = rr_drop_encode(&d, probe, &size);

	if (st == RR_OK) {
		st = rr_consensus_propose(srv->data.consensus, RR_TXLOG_TOPIC_DETACH, size, fill_detach, &d,
		                          &srv->follow_index);
	}

	if (st == RR_OK) {
		/* Staged transactions end now: a commit after this entry would find no topic. */
		srv->drop_index = srv->follow_index;
		srv->drop_topic_id = d.topic_id;
		rr_srvtxn_abort_topic(srv, d.topic_id);
	}

	return st;
}

/*
 * Propose the first difference. The table of this node can be behind the one that an earlier leader
 * followed: an id above its mark is a topic it has not seen, not a dropped one.
 */
static rr_status_t follow_one(struct rr_server *srv, bool *same)
{
	const rr_apply_t *cl = srv->cluster.replay.apply;
	const rr_apply_t *data = srv->data.replay.apply;
	rr_topic_def_t want;
	rr_topic_def_t have;

	*same = false;

	/* Detach first: a topic that was made again under the same name uses the same folder. */
	for (size_t i = 0; i < rr_apply_topic_count(data); i++) {
		uint32_t id = rr_apply_topic_id_at(data, i);

		if (id <= rr_apply_topic_id_hwm(cl) && rr_apply_topic_def(cl, id, &want) != RR_OK &&
		    rr_apply_topic_def(data, id, &have) == RR_OK) {
			return detach(srv, &have);
		}
	}

	for (size_t i = 0; i < rr_apply_topic_count(cl); i++) {
		uint32_t id = rr_apply_topic_id_at(cl, i);

		if (rr_apply_topic_def(cl, id, &want) != RR_OK) {
			continue;
		}

		bool attached = rr_apply_topic_def(data, id, &have) == RR_OK;

		if (attached ? want.settings_version > have.settings_version
		             : id > rr_apply_topic_id_hwm(data)) {
			return attach(srv, &want);
		}
	}

	*same = true;
	return RR_OK;
}

void rr_srvtopic_follow_tick(struct rr_server *srv)
{
	uint64_t term = rr_consensus_term(srv->data.consensus);
	uint64_t epoch = rr_apply_topics_epoch(srv->cluster.replay.apply) + 1u;
	bool same = false;

	if (!rr_consensus_is_leader(srv->data.consensus)) {
		return;
	}

	if (term != srv->follow_term) {
		srv->follow_term = term;
		srv->follow_index = 0;
		srv->follow_epoch = 0;
	}

	if (epoch == srv->follow_epoch ||
	    srv->follow_index > rr_consensus_applied_index(srv->data.consensus) ||
	    rr_server_queue_room(srv) == 0) {
		return;
	}

	rr_status_t st = follow_one(srv, &same);

	if (st != RR_OK) {
		RR_LOG_DEBUG("the data group cannot follow the topic table yet, status %d", (int) st);
	} else if (same) {
		srv->follow_epoch = epoch;
	}
}

bool rr_server_topic_settled(const rr_server_t *srv, uint64_t index, uint32_t topic_id)
{
	if (rr_consensus_applied_index(srv->cluster.consensus) < index) {
		return false;
	}

	rr_topic_def_t want;
	rr_topic_def_t have;
	bool listed = rr_apply_topic_def(srv->cluster.replay.apply, topic_id, &want) == RR_OK;
	bool attached = rr_apply_topic_def(srv->data.replay.apply, topic_id, &have) == RR_OK;

	if (listed && attached) {
		return have.settings_version >= want.settings_version;
	}

	return listed ? topic_id <= rr_apply_topic_id_hwm(srv->data.replay.apply) : !attached;
}
