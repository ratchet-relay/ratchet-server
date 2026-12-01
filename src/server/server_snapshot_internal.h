#ifndef RR_SERVER_SNAPSHOT_INTERNAL_H
#define RR_SERVER_SNAPSHOT_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/server/snapshot.h"

#include "ratchet/server/snapshot_install.h"

struct rr_server;

/* Close the receiver and delete the staging folder. Safe when none is open. */
void rr_srvsnap_recv_drop(struct rr_server *srv);

/* The install paths of this server. staging is a buffer of cap bytes that holds
 * <datadir>/snapshot-in. */
rr_status_t rr_srvsnap_install_cfg(const struct rr_server *srv, rr_snapshot_install_cfg_t *out,
                                   char *staging, size_t cap);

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
bool rr_srvsnap_pinned(const struct rr_server *srv, const char *topic, uint32_t part,
                       uint64_t base);

/* Add one file to the manifest. dek is NULL for a file without a key. */
rr_status_t rr_srvsnap_add_file(rr_snapshot_t *s, const char *rel, uint64_t length, uint8_t flags,
                                const uint8_t *dek);

/*
 * The staged copy of the replicated extension files at a checkpoint index: hard links in
 * <datadir>/snapshot-stage/<index>/, with the layout of <datadir>/extensions/. A write of a blob or
 * a global file replaces the file, so a link keeps the bytes of the checkpoint. Raft thread.
 *
 * stage: link the files for index and delete older stages, except the one that the held manifest
 * uses. A failure leaves the previous stage in place. Nothing is created when there are no files.
 * add: list the staged files of the manifest index into the manifest. RR_ERR_CONFLICT when the
 * stage is not the one for the manifest index.
 * wipe: delete every stage (at start, and nothing may hold one then).
 * clean: delete every stage except the newest and the held one.
 * path: the folder of the stage of index.
 */
rr_status_t rr_srvsnap_stage(struct rr_server *srv, uint64_t index);
/* Delete a file, or a folder with everything in it. Missing is fine. */
void rr_srvsnap_remove_tree(char *path);

rr_status_t rr_srvsnap_stage_add(const struct rr_server *srv, rr_snapshot_t *s);
void rr_srvsnap_stage_wipe(struct rr_server *srv);
void rr_srvsnap_stage_clean(struct rr_server *srv);
rr_status_t rr_srvsnap_stage_path(const struct rr_server *srv, uint64_t index, char *out,
                                  size_t cap);

#endif
