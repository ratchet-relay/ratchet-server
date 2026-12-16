/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_SERVER_INDEX_INTERNAL_H
#define RR_SERVER_INDEX_INTERNAL_H

#include <stdbool.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/storage/segment.h"
#include "ratchet/txn/idset.h"

struct rr_server;
struct rr_server_group;

typedef struct rr_srvidx rr_srvidx_t;

/*
 * The index thread: one per node. It writes the id index and the sequence index of each sealed
 * partition file in <data_dir>/.staging, and the Raft thread moves them into the partition folder
 * at its tick (server_index.c). The Raft thread owns everything here but the queues.
 */

/* Empty the staging folder and start the thread. Before any group opens. */
rr_status_t rr_srvidx_start(struct rr_server *srv);

/* The start_seal op of the apply (see rr_apply_topic_ops_t). ctx is the group. */
rr_status_t rr_srvidx_seal(void *ctx, const rr_topic_def_t *def, uint32_t part, rr_segment_t *old,
                           uint64_t below, rr_idset_t *ids);

/*
 * The seal_wait op of the apply: wait up to 100 ms for the job of the partition and install it. A
 * failed job, or one still running then, returns without it.
 */
void rr_srvidx_wait(void *ctx, const rr_topic_def_t *def, uint32_t part);

/*
 * Queue a job that makes the .idx of a sealed file that has none, from the file. Its ids are in
 * memory already, so the apply is not told. The file is pinned until the job ends.
 */
rr_status_t rr_srvidx_rebuild(struct rr_server_group *g, const rr_topic_def_t *def, uint32_t part,
                              uint64_t base_offset);

/* Install the finished jobs, queue the retries that are due and check for a stalled job. */
void rr_srvidx_tick(struct rr_server *srv);

/* A job holds the file of this partition with this base offset: retention keeps it. */
bool rr_srvidx_pinned(const struct rr_server_group *g, uint32_t topic_id, uint32_t part,
                      uint64_t base_offset);

/* The group is closed: end its jobs. A running one ends when the thread hands it back. */
void rr_srvidx_drop_group(struct rr_server_group *g);

/* A job has waited RR_SRVIDX_HANG_US or more: health is DEGRADED. Raft thread. */
bool rr_srvidx_stalled(const struct rr_server *srv);

/* No job is queued, running or waiting to be installed. */
bool rr_srvidx_idle(const struct rr_server *srv);

/*
 * Stop the thread: free the jobs that never started, let the running one end at its next step and
 * drop every result. The files they would have made are made again when the groups open.
 */
void rr_srvidx_stop(struct rr_server *srv);

#endif
