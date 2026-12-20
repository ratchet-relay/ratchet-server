/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_REPLAY_H
#define RR_REPLAY_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/storage/metafile.h"
#include "ratchet/storage/segment.h"
#include "ratchet/storage/txlog.h"
#include "ratchet/txn/apply.h"

/*
 * Replay at start. It brings the segments up to the end of the transaction log and writes a new
 * checkpoint. Run it before the flusher starts, on the thread that will own the log.
 *
 * Steps: load the metadata file (none means a new node: applied index 0, sequences from 1, offsets
 * from 0), check it against the log and the segments, create the apply step with the checkpoint,
 * apply every log entry after the applied index, sync the segments, save a new checkpoint.
 *
 * Every entry in the log counts as committed. That holds for one voting node, where open has
 * synced all entries. A cluster needs the commit index from consensus (milestone 8).
 *
 * The caller opens the log and the segments, and keeps them open. It passes every topic it made
 * itself, with the segment of each partition in partition order. A topic that the checkpoint holds
 * with its TOPIC_CREATE config, and the caller did not pass, is opened through topic_ops (see
 * txn/apply.h), which also gives the apply step its ops for topics created later. Without topic_ops
 * such a topic is lost data. Topics come from TOPIC_CREATE entries until the metadata group exists.
 *
 * RR_ERR_CORRUPT means lost data and the node must refuse to start: a segment holds fewer messages
 * than the checkpoint, the log ends before the applied index, the log no longer holds the entries
 * after the applied index, a topic differs from the checkpoint, or the metadata file is damaged.
 * PREPARE and ABORT entries return RR_ERR_UNIMPL (the apply step does not handle them yet).
 */
typedef struct rr_replay_topic {
	uint32_t topic_id;
	uint32_t partition_count;
	rr_segment_t *const *segments;
} rr_replay_topic_t;

typedef struct rr_replay_config {
	rr_txlog_t *log;
	const char *meta_dir;
	uint32_t group_id;
	const rr_replay_topic_t *topics;
	size_t topic_count;
	const rr_apply_topic_ops_t *topic_ops; /* NULL: no TOPIC_CREATE entries */
	uint8_t *segment_buf;                  /* see rr_apply_create */
	bool default_group_row;                /* the group table always has the default group's row */
} rr_replay_config_t;

typedef struct rr_replay_result {
	rr_apply_t *apply;          /* ready for the next entry. Destroy it with rr_apply_destroy */
	rr_meta_t meta;             /* the saved state. Keep it to save the next checkpoint */
	uint64_t term;              /* the term of the last log entry, 0 for an empty log */
	uint64_t last_commit_ts_us; /* for the flusher: the larger of the saved and replayed times */
	uint64_t entries_applied;
} rr_replay_result_t;

/*
 * The first half of rr_replay_run: load the metadata file, check it, and create the apply step at
 * the checkpoint. It applies nothing and saves nothing. Consensus then re-applies the entries after
 * the applied index (see consensus/consensus.h). out->term comes from the log, last_commit_ts_us
 * from the saved state and the log.
 */
rr_status_t rr_replay_open(const rr_replay_config_t *cfg, rr_replay_result_t *out);

/* *out is empty after an error. Release a result with rr_replay_result_free. */
rr_status_t rr_replay_run(const rr_replay_config_t *cfg, rr_replay_result_t *out);
void rr_replay_result_free(rr_replay_result_t *r);

#endif
