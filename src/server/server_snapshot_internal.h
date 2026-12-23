/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_SERVER_SNAPSHOT_INTERNAL_H
#define RR_SERVER_SNAPSHOT_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/consensus/consensus.h"
#include "ratchet/server/snapshot.h"
#include "ratchet/server/snapshot_install.h"
#include "ratchet/server/snapshot_recv.h"
#include "ratchet/storage/metafile.h"

struct rr_server;
struct rr_server_group;

/*
 * The public snapshot calls (server.h, snapshot.h) for any group. Those of the cluster group carry
 * its meta.mta and its extension files. Raft thread.
 */
rr_status_t rr_srvsnap_build(struct rr_server_group *g, rr_snapshot_t *out);
rr_status_t rr_srvsnap_acquire(struct rr_server_group *g, const rr_snapshot_t **out);
void rr_srvsnap_release(struct rr_server_group *g);
rr_status_t rr_srvsnap_store(struct rr_server_group *g, uint64_t index, uint64_t offset,
                             const uint8_t *data, size_t len, bool last);
rr_status_t rr_srvsnap_load(struct rr_server_group *g, uint64_t index, uint64_t term,
                            rr_consensus_member_t *members, size_t max, size_t *count);

/* Close the receiver and delete the staging folders of the group. Safe when none is open. */
void rr_srvsnap_recv_drop(struct rr_server_group *g);

/* Replace the empty state of a data group with a verified staging folder (server.h). Raft thread.
 */
rr_status_t rr_srvsnap_install(struct rr_server_group *g, const char *staging, uint64_t index,
                               uint64_t term, rr_consensus_member_t *members, size_t max,
                               size_t *count);

/* The folders that a group receives a snapshot into. topics is empty for the cluster group. */
typedef struct rr_srvsnap_paths {
	char staging[1024];
	char topics[RR_SNAPSHOT_RECV_TOPICS_MAX + 1u];
} rr_srvsnap_paths_t;

/* The install paths of a group. out points into paths, which must live as long as out. */
rr_status_t rr_srvsnap_install_cfg(const struct rr_server_group *g, rr_snapshot_install_cfg_t *out,
                                   rr_srvsnap_paths_t *paths);

/* The member list that a checkpoint holds. */
void rr_srvsnap_members(const rr_meta_t *m, rr_consensus_member_t *out, size_t max, size_t *count);

/* After an install: take the log floor from the new log and start its flusher. */
rr_status_t rr_srvsnap_restart_writer(struct rr_server_group *g);

/* The bytes of the record that comes before the data of file f in the stream. */
static inline uint64_t rr_srvsnap_record_len(const rr_snapshot_file_t *f)
{
	return 2u + f->name_len + 8u + 1u +
	       ((f->flags & RR_SNAPSHOT_FILE_ENCRYPTED) != 0 ? RR_KEY_BYTES : 0u);
}

/*
 * True when the held manifest lists the segment file. Raft thread. The retention step skips such a
 * file.
 */
bool rr_srvsnap_pinned(const struct rr_server_group *g, const char *topic, uint32_t part,
                       uint64_t base);

/* Add one file to the manifest. dek is NULL for a file without a key. */
rr_status_t rr_srvsnap_add_file(rr_snapshot_t *s, const char *rel, uint64_t length, uint8_t flags,
                                const uint8_t *dek);

/*
 * The staged copy of the extension files of a group at a checkpoint index: hard links in
 * <files_dir>/snapshot-stage/<index>/, with the layout of <files_dir>/extensions/. A write of a
 * blob or a global file replaces the file, so a link keeps the bytes of the checkpoint. Raft
 * thread.
 *
 * stage: link the files for index. A failure leaves the previous stage in place. Nothing is created
 * when there are no files. done: make the stage of index the one that add uses, once the snapshot
 * index is set, and delete the others, except the one that the held manifest uses.
 * add: list the staged files of the manifest index into the manifest. RR_ERR_CONFLICT when the
 * stage is not the one for the manifest index.
 * wipe: delete every stage (at start, and nothing may hold one then).
 * clean: delete every stage except the newest and the held one.
 * path: the folder of the stage of index.
 */
rr_status_t rr_srvsnap_stage(struct rr_server_group *g, uint64_t index);
void rr_srvsnap_stage_done(struct rr_server_group *g, uint64_t index);
/* Delete a file, or a folder with everything in it. Missing is fine. */
void rr_srvsnap_remove_tree(char *path);

rr_status_t rr_srvsnap_stage_add(const struct rr_server_group *g, rr_snapshot_t *s);
void rr_srvsnap_stage_wipe(struct rr_server_group *g);
void rr_srvsnap_stage_clean(struct rr_server_group *g);
rr_status_t rr_srvsnap_stage_path(const struct rr_server_group *g, uint64_t index, char *out,
                                  size_t cap);

#endif
