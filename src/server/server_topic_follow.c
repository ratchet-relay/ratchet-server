/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/drop_payload.h"
#include "ratchet/format/ext_payload.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/server/server.h"
#include "ratchet/storage/extblob.h"
#include "server_client_internal.h"
#include "server_clock_internal.h"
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

static rr_status_t fill_ext(void *ctx, uint8_t *out, size_t len)
{
	size_t written = 0;
	rr_status_t st = rr_ext_change_encode(ctx, out, &written);

	return st == RR_OK && written != len ? RR_ERR_INVALID : st;
}

/* The topic as it was created. The extension changes since then follow, one by one. */
static rr_status_t attach(rr_server_group_t *g, const rr_topic_def_t *want)
{
	uint8_t probe[RR_TOPIC_ATTACH_MAX_BYTES];
	size_t size = 0;
	rr_topic_def_t first = *want;
	rr_topic_def_t *def = &first;

	first.ext_version = 1;
	first.ext_count = 0;

	for (uint32_t i = 0; i < want->ext_count; i++) {
		if (want->exts[i].blob_version == 0) {
			first.exts[first.ext_count++] = want->exts[i];
		}
	}

	rr_status_t st = rr_topic_attach_encode(def, probe, &size);

	if (st == RR_OK) {
		st = rr_srvfull_propose(g, RR_TXLOG_TOPIC_ATTACH, size, fill_attach, def, &g->follow_index);
	}

	return st;
}

static bool has_ext(const rr_topic_def_t *def, const char *name)
{
	for (uint32_t i = 0; i < def->ext_count; i++) {
		if (strcmp(def->exts[i].name, name) == 0) {
			return true;
		}
	}

	return false;
}

/* The oldest blob change that the data group lacks, or else the newest extension version. */
static uint32_t next_ext_version(const rr_topic_def_t *want, uint32_t have)
{
	uint32_t next = want->ext_version;

	for (uint32_t i = 0; i < want->ext_count; i++) {
		uint32_t v = want->exts[i].blob_version;

		next = v > have && v < next ? v : next;
	}

	return next;
}

#define BLOB_RETRY_US 1000000u

/* One step: an entry has at most RR_EXT_BLOB_MAX_BYTES of blobs, so it carries one change. */
static rr_status_t follow_ext(rr_server_group_t *g, const rr_topic_def_t *want,
                              const rr_topic_def_t *have, bool *unreadable)
{
	struct rr_server *srv = g->srv;
	uint32_t version = next_ext_version(want, have->ext_version);
	uint8_t *blobs[RR_TOPIC_EXTS_MAX] = {0};
	rr_ext_change_t c = {.topic_id = want->topic_id, .expected_version = version - 1u};
	const uint8_t *kek = NULL;
	rr_status_t st = rr_server_topic_kek(srv, want->encrypted, &kek);

	memcpy(c.topic_name, want->name, sizeof(c.topic_name));

	for (uint32_t i = 0; i < want->ext_count && st == RR_OK; i++) {
		const rr_topic_ext_t *x = &want->exts[i];

		/* Enabled by a later step. */
		if (x->blob_version > version && !has_ext(have, x->name)) {
			continue;
		}

		rr_ext_row_t *row = &c.rows[c.count++];

		row->ext = *x;

		if (x->blob_version != version) {
			row->ext.flags |= RR_TOPIC_EXT_KEEP_BLOB;
			continue;
		}

		size_t len = 0;

		st = rr_extblob_read(srv->cluster.files_dir, want->topic_id, x->name, kek, &blobs[i], &len);
		row->blob = blobs[i];
		row->blob_len = (uint32_t) len;

		if (st != RR_OK) {
			*unreadable = true;
			RR_LOG_ERROR("cannot read the blob of an extension, status %d: its changes wait "
			             "(topic_id = %u, extension = %s)",
			             (int) st, (unsigned) want->topic_id, x->name);
		}
	}

	size_t size = st == RR_OK ? rr_ext_change_size(&c) : 0;

	if (st == RR_OK) {
		st = size == 0
		         ? RR_ERR_INVALID
		         : rr_srvfull_propose(g, RR_TXLOG_TOPIC_EXT, size, fill_ext, &c, &g->follow_index);
	}

	for (size_t i = 0; i < RR_TOPIC_EXTS_MAX; i++) {
		rr_free(blobs[i]);
	}

	return st;
}

static rr_status_t detach(rr_server_group_t *g, const rr_topic_def_t *def)
{
	struct rr_server *srv = g->srv;
	uint8_t probe[RR_DROP_PAYLOAD_MAX_BYTES];
	size_t size = 0;
	rr_drop_t d = {.topic_id = def->topic_id};

	memcpy(d.name, def->name, sizeof(d.name));

	rr_status_t st = rr_drop_encode(&d, probe, &size);

	if (st == RR_OK) {
		st = rr_srvfull_propose(g, RR_TXLOG_TOPIC_DETACH, size, fill_detach, &d, &g->follow_index);
	}

	if (st == RR_OK) {
		/* Staged transactions end now: a commit after this entry would find no topic. */
		g->drop_index = g->follow_index;
		g->drop_topic_id = d.topic_id;
		rr_srvtxn_abort_topic(srv, d.topic_id);
	}

	return st;
}

/* A blocked attach starts the skip with one checkpoint; a full pass with none ends it. */
static void note_skip(rr_server_group_t *g, const char *name, uint32_t dropped)
{
	uint64_t now = 0;

	if (rr_srvclock_us(&now) != RR_OK) {
		now = 0;
	}

	if (name != NULL && !g->attach_skip) {
		g->attach_skip = true;
		g->attach_skip_since_us = now;
		g->attach_skip_warn_us = now;
		g->attach_skip_tomb = dropped;
		g->ckpt_now = true;
		RR_LOG_INFO("a new topic is not attached until the files of its dropped namesake are "
		            "deleted (group = %u, topic = %s, dropped topic_id = %u)",
		            (unsigned) g->id, name, (unsigned) dropped);
	} else if (name == NULL && g->attach_skip) {
		RR_LOG_INFO("the files of its dropped namesake are deleted: the new topic is attached "
		            "after %llu ms (group = %u, dropped topic_id = %u)",
		            (unsigned long long) ((now - g->attach_skip_since_us) / 1000u),
		            (unsigned) g->id, (unsigned) g->attach_skip_tomb);
		g->attach_skip = false;
		g->attach_skip_since_us = 0;
		g->attach_skip_warn_us = 0;
		g->attach_skip_tomb = 0;
	}
}

/*
 * Propose the first difference. The table of this node can be behind the one that an earlier leader
 * followed: an id above its mark is a topic it has not seen, not a dropped one.
 */
static rr_status_t follow_one(rr_server_group_t *g, bool *same)
{
	struct rr_server *srv = g->srv;
	const rr_apply_t *cl = srv->cluster.replay.apply;
	const rr_apply_t *data = g->replay.apply;
	rr_topic_def_t want;
	rr_topic_def_t have;
	rr_status_t failed = RR_OK;
	char blocked[RR_TOPIC_NAME_MAX];
	uint32_t dropped = 0;

	*same = false;
	blocked[0] = '\0';

	/* Detach first: a topic that was made again under the same name uses the same folder. */
	for (size_t i = 0; i < rr_apply_topic_count(data); i++) {
		uint32_t id = rr_apply_topic_id_at(data, i);

		if (id <= rr_apply_topic_id_hwm(cl) && rr_apply_topic_def(cl, id, &want) != RR_OK &&
		    rr_apply_topic_def(data, id, &have) == RR_OK) {
			return detach(g, &have);
		}
	}

	for (size_t i = 0; i < rr_apply_topic_count(cl); i++) {
		uint32_t id = rr_apply_topic_id_at(cl, i);

		if (rr_apply_topic_def(cl, id, &want) != RR_OK || want.group_id != g->id) {
			continue;
		}

		bool attached = rr_apply_topic_def(data, id, &have) == RR_OK;

		/*
		 * A newer id attached first would raise the mark past the blocked one, so the walk stops:
		 * it is in id order and every attached topic has a lower id, so no alter comes after.
		 */
		if (!attached && id > rr_apply_topic_id_hwm(data)) {
			if (!rr_srvtomb_blocks(g, want.name)) {
				return attach(g, &want);
			}

			for (size_t t = 0; t < g->tomb_count; t++) {
				if (strcmp(g->tombs[t].name, want.name) == 0) {
					dropped = g->tombs[t].topic_id;
				}
			}

			memcpy(blocked, want.name, sizeof(blocked));
			break;
		}

		if (attached && want.settings_version > have.settings_version) {
			return attach(g, &want);
		}

		if (attached && want.ext_version > have.ext_version) {
			bool unreadable = false;
			rr_status_t st = follow_ext(g, &want, &have, &unreadable);

			if (!unreadable) {
				return st;
			}

			/* The other topics go on. */
			failed = st;
		}
	}

	note_skip(g, blocked[0] != '\0' ? blocked : NULL, dropped);

	if (failed != RR_OK) {
		uint64_t now = 0;

		g->follow_retry_us = rr_srvclock_us(&now) == RR_OK ? now + BLOB_RETRY_US : 0;
		return failed;
	}

	*same = blocked[0] == '\0';
	return RR_OK;
}

void rr_srvtopic_follow_tick(rr_server_group_t *g)
{
	struct rr_server *srv = g->srv;
	uint64_t term = rr_consensus_term(g->consensus);
	uint64_t epoch = rr_apply_topics_epoch(srv->cluster.replay.apply) + 1u;
	bool same = false;

	if (!rr_consensus_is_leader(g->consensus)) {
		return;
	}

	if (term != g->follow_term) {
		g->follow_term = term;
		g->follow_index = 0;
		g->follow_epoch = 0;
	}

	if (epoch == g->follow_epoch || g->follow_index > rr_consensus_applied_index(g->consensus) ||
	    rr_server_queue_room(srv) == 0) {
		return;
	}

	if (g->follow_retry_us != 0) {
		uint64_t now = 0;

		if (rr_srvclock_us(&now) == RR_OK && now < g->follow_retry_us) {
			return;
		}

		g->follow_retry_us = 0;
	}

	rr_status_t st = follow_one(g, &same);

	if (st != RR_OK) {
		RR_LOG_DEBUG("the data group cannot follow the topic table yet, status %d", (int) st);
	} else if (same) {
		g->follow_epoch = epoch;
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

	for (const rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		bool attached = rr_apply_topic_def(g->replay.apply, topic_id, &have) == RR_OK;

		if (!listed && attached) {
			return false;
		}

		if (listed && g->id == want.group_id) {
			return attached ? have.settings_version >= want.settings_version &&
			                      have.ext_version >= want.ext_version
			                : topic_id <= rr_apply_topic_id_hwm(g->replay.apply);
		}
	}

	/* The group of a listed topic is not open on this node yet, or this node does not run it. */
	return !listed || rr_srvmember_elsewhere(srv, want.group_id);
}
