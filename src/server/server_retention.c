/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdlib.h>
#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/detach_payload.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/server/server.h"
#include "ratchet/storage/idindex.h"
#include "ratchet/storage/segment_files.h"
#include "ratchet/storage/seqindex.h"
#include "ratchet/txn/apply.h"
#include "server_clock_internal.h"
#include "server_index_internal.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

#define TOPIC_PATH_MAX (RR_PATH_MAX + RR_TOPIC_NAME_MAX + 48)

uint64_t rr_server_file_bytes(const char *path)
{
	rr_file_t f;
	uint64_t size = 0;

	f.fd = -1;

	if (rr_file_open(path, RR_FILE_READ, &f) != RR_OK) {
		return 0;
	}

	if (rr_file_size(&f, &size) != RR_OK) {
		size = 0;
	}

	rr_file_close(&f);
	return size;
}

/* Unlink one file of a partition. A file that is already gone is not an error. */
static rr_status_t unlink_part(const char *path, bool *removed)
{
	rr_status_t st = rr_file_unlink(path);

	*removed = *removed || st == RR_OK;
	return st == RR_ERR_NOT_FOUND ? RR_OK : st;
}

static rr_status_t detach_files(rr_server_group_t *g, const rr_topic_def_t *def, uint32_t part,
                                uint64_t floor_offset, rr_ext_detach_event_t *ev)
{
	char dir[TOPIC_PATH_MAX];
	char pdir[TOPIC_PATH_MAX];
	char path[TOPIC_PATH_MAX];
	uint64_t *bases = NULL;
	size_t count = 0;
	bool removed = false;
	rr_status_t st = rr_server_topic_dir(g, def->name, dir, sizeof(dir));

	if (st == RR_OK) {
		st = rr_segment_part_dir(dir, part, pdir, sizeof(pdir));
	}

	if (st == RR_OK) {
		st = rr_segment_list(dir, part, &bases, &count);
	}

	/* A file ends where the next one starts. The newest file has no successor and stays. */
	for (size_t i = 0; st == RR_OK && i + 1 < count && bases[i + 1] <= floor_offset; i++) {
		if (rr_srvsnap_pinned(g, def->name, part, bases[i]) ||
		    rr_srvidx_pinned(g, def->topic_id, part, bases[i]) ||
		    (g->replay.apply != NULL &&
		     rr_apply_seal_waits(g->replay.apply, def->topic_id, part, bases[i]))) {
			continue;
		}

		/* Indexes first: after a crash, a file left without its index gets it made again. */
		st = rr_seqindex_path(dir, part, bases[i], path, sizeof(path));

		if (st == RR_OK) {
			st = unlink_part(path, &removed);
		}

		if (st == RR_OK) {
			st = rr_idindex_path(dir, part, bases[i], path, sizeof(path));
		}

		if (st == RR_OK) {
			st = unlink_part(path, &removed);
		}

		if (st == RR_OK) {
			st = rr_segment_file_path(dir, part, bases[i], path, sizeof(path));
		}

		uint64_t bytes = st == RR_OK && ev->start_us != 0 ? rr_server_file_bytes(path) : 0;

		if (st == RR_OK) {
			st = rr_file_unlink(path);
		}

		if (st == RR_OK) {
			removed = true;
			ev->files++;
			ev->bytes += bytes;
		} else if (st == RR_ERR_NOT_FOUND) {
			st = RR_OK;
		}
	}

	rr_free(bases);

	if (removed) {
		rr_status_t dst = rr_dir_sync(pdir);

		st = st == RR_OK ? dst : st;
	}

	return st;
}

rr_status_t rr_server_detach_files(void *ctx, const rr_topic_def_t *def, uint32_t part,
                                   uint64_t floor_offset, uint64_t index)
{
	rr_server_group_t *g = ctx;
	rr_ext_detach_event_t ev = {0};

	ev.size = (uint32_t) sizeof(ev);
	ev.topic_id = def->topic_id;
	ev.partition = part;
	ev.floor_offset = floor_offset;
	ev.start_us = rr_hooks_active() ? rr_hooks_now_us() : 0;
	ev.group_id = g->id;
	ev.group_role = ev.start_us != 0 ? rr_srvext_role(g) : 0u;

	/* A checkpoint begun before the entry names the files this deletes; a later one waited for it.
	 */
	if (g->ckpt_pending && g->ckpt_index < index) {
		rr_server_checkpoint_abandon(g);
	}

	rr_status_t st = detach_files(g, def, part, floor_offset, &ev);

	if (ev.start_us != 0 && (ev.files > 0 || st != RR_OK)) {
		rr_hooks_after_detach(&ev, st == RR_OK ? 0 : 1, rr_apply_ext_mask(def));
	}

	return st;
}

typedef struct part_plan {
	uint64_t floor;     /* the base offset of the oldest file that stays, 0 when none goes */
	uint64_t first_seq; /* the first sequence in that file, 0 when the partition has no message */
	bool cut;
} part_plan_t;

static rr_status_t plan_partition(const rr_server_group_t *g, const rr_topic_def_t *def,
                                  uint32_t part, uint64_t cutoff_us, part_plan_t *out)
{
	char dir[TOPIC_PATH_MAX];
	char path[TOPIC_PATH_MAX];
	uint64_t *bases = NULL;
	size_t count = 0;
	size_t keep = 0;
	rr_status_t st = rr_server_topic_dir(g, def->name, dir, sizeof(dir));

	memset(out, 0, sizeof(*out));

	if (st == RR_OK) {
		st = rr_segment_list(dir, part, &bases, &count);
	}

	if (st == RR_OK && count == 0) {
		st = RR_ERR_NOT_FOUND;
	}

	/* A file goes when the first message of the next file is older than the cutoff. */
	for (size_t i = 1; st == RR_OK && i < count; i++) {
		uint64_t seq = 0;
		uint64_t ts = 0;
		bool has = false;

		st = rr_segment_file_path(dir, part, bases[i], path, sizeof(path));

		if (st == RR_OK) {
			st = rr_segment_first_block(path, &seq, &ts, &has);
		}

		if (st != RR_OK || !has || ts >= cutoff_us) {
			break;
		}

		keep = i;
	}

	if (st == RR_OK) {
		uint64_t ts = 0;
		bool has = false;

		st = rr_segment_file_path(dir, part, bases[keep], path, sizeof(path));

		if (st == RR_OK) {
			st = rr_segment_first_block(path, &out->first_seq, &ts, &has);
		}

		out->first_seq = has ? out->first_seq : 0;
		out->floor = keep > 0 ? bases[keep] : 0;
		out->cut = keep > 0;
	}

	rr_free(bases);
	return st;
}

/* Every sequence from first_seq up must be whole in every partition: take the highest start. */
static rr_status_t plan_topic(const rr_server_group_t *g, const rr_topic_def_t *def,
                              uint64_t cutoff_us, rr_detach_t *d, bool *cut)
{
	*cut = false;
	memset(d, 0, sizeof(*d));
	d->topic_id = def->topic_id;
	d->part_count = def->partition_count;
	d->first_seq = 1;

	for (uint32_t p = 0; p < def->partition_count; p++) {
		part_plan_t pp;
		rr_status_t st = plan_partition(g, def, p, cutoff_us, &pp);

		if (st != RR_OK) {
			return st;
		}

		d->floors[p] = pp.floor;
		d->first_seq = pp.first_seq > d->first_seq ? pp.first_seq : d->first_seq;
		*cut = *cut || pp.cut;
	}

	return RR_OK;
}

/* The files of a partition that end at or below the floor, as detach_files would delete them. */
static rr_status_t count_cut(const rr_server_group_t *g, const rr_topic_def_t *def, uint32_t part,
                             uint64_t floor_offset, rr_srvret_preview_t *out)
{
	char dir[TOPIC_PATH_MAX];
	char path[TOPIC_PATH_MAX];
	uint64_t *bases = NULL;
	size_t count = 0;
	rr_status_t st = rr_server_topic_dir(g, def->name, dir, sizeof(dir));

	if (st == RR_OK) {
		st = rr_segment_list(dir, part, &bases, &count);
	}

	for (size_t i = 0; st == RR_OK && i + 1 < count && bases[i + 1] <= floor_offset; i++) {
		st = rr_segment_file_path(dir, part, bases[i], path, sizeof(path));

		if (st == RR_OK) {
			out->files++;
			out->bytes += rr_server_file_bytes(path);
		}
	}

	rr_free(bases);
	return st;
}

rr_status_t rr_srvret_preview(const rr_server_group_t *g, const rr_topic_def_t *def,
                              uint64_t retention_ms, rr_srvret_preview_t *out)
{
	rr_detach_t d;
	bool cut = false;
	uint64_t last = rr_apply_last_commit_ts(g->replay.apply);

	memset(out, 0, sizeof(*out));

	if (retention_ms == 0 || retention_ms > UINT64_MAX / 1000u || last <= retention_ms * 1000u) {
		return RR_OK;
	}

	rr_status_t st = plan_topic(g, def, last - retention_ms * 1000u, &d, &cut);

	if (st != RR_OK || !cut) {
		return st;
	}

	for (uint32_t p = 0; st == RR_OK && p < def->partition_count; p++) {
		if (d.floors[p] != 0) {
			st = count_cut(g, def, p, d.floors[p], out);
		}
	}

	out->first_seq = d.first_seq;
	return st;
}

static rr_status_t fill_detach(void *ctx, uint8_t *out, size_t len)
{
	size_t written = 0;
	rr_status_t st = rr_detach_encode(ctx, out, &written);

	return st == RR_OK && written != len ? RR_ERR_INVALID : st;
}

static void propose_topic(rr_server_group_t *g, uint32_t topic_id)
{
	struct rr_server *srv = g->srv;
	rr_topic_def_t def;
	rr_detach_t d;
	bool cut = false;
	uint64_t last = rr_apply_last_commit_ts(g->replay.apply);

	if (rr_apply_topic_def(g->replay.apply, topic_id, &def) != RR_OK || def.retention_ms == 0 ||
	    def.retention_ms > UINT64_MAX / 1000u || last <= def.retention_ms * 1000u) {
		return;
	}

	rr_status_t st = plan_topic(g, &def, last - def.retention_ms * 1000u, &d, &cut);

	if (st != RR_OK) {
		RR_LOG_WARN("cannot plan the retention of a topic, status %d (topic_id = %u)", (int) st,
		            (unsigned) topic_id);
		return;
	}

	uint8_t probe[RR_DETACH_PAYLOAD_MAX_BYTES];
	size_t size = 0;

	if (!cut || rr_server_queue_room(srv) == 0 || rr_detach_encode(&d, probe, &size) != RR_OK) {
		return;
	}

	uint64_t index = 0;

	st = rr_srvfull_propose(g, RR_TXLOG_DETACH, size, fill_detach, &d, &index);

	if (st == RR_OK) {
		g->detach_index = index;
	} else {
		RR_LOG_WARN("cannot propose a retention cut, status %d (topic_id = %u)", (int) st,
		            (unsigned) topic_id);
	}
}

void rr_srvret_tick(rr_server_group_t *g)
{
	struct rr_server *srv = g->srv;
	uint64_t now = 0;

	if (!rr_consensus_is_leader(g->consensus) || rr_srvclock_us(&now) != RR_OK) {
		return;
	}

	if (g->retention_last_us != 0 &&
	    now - g->retention_last_us < srv->cfg.global.retention_check_interval_ms * 1000u) {
		return;
	}

	g->retention_last_us = now;

	/* Files a cut still waits to delete would be planned again. */
	if (g->detach_index > rr_consensus_applied_index(g->consensus) ||
	    rr_apply_detach_pending(g->replay.apply)) {
		return;
	}

	size_t topics = rr_apply_topic_count(g->replay.apply);

	for (size_t i = 0; i < topics; i++) {
		propose_topic(g, rr_apply_topic_id_at(g->replay.apply, i));

		/* One cut at a time: the next one is planned after this one is applied. */
		if (g->detach_index > rr_consensus_applied_index(g->consensus)) {
			return;
		}
	}
}
