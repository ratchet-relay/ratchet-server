/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_SNAPSHOT_INSTALL_H
#define RR_SNAPSHOT_INSTALL_H

#include <stdbool.h>
#include <stdint.h>

#include "ratchet/core/status.h"

/* The staged topic folders of a group are in data_dir/RR_SNAPSHOT_TOPICS_STAGING. */
#define RR_SNAPSHOT_TOPICS_STAGING ".snapshot-in"

/*
 * Put a verified staging folder (see snapshot_recv.h) in place on a node that holds no state.
 * Every folder is a path in full. The log of the node must be closed.
 */
typedef struct rr_snapshot_install_cfg {
	const char *staging;   /* the staging folder: meta.mta, extensions/ */
	const char *group_dir; /* <txlog_dir>/<group id>: the log, meta.mta and the marker */
	const char *data_dir;  /* the topic folders. NULL for a group that has no topic files */
	const char *datadir;   /* holds extensions/, on the staging filesystem. NULL with data_dir */
	/* The staged topic folders, on the data_dir filesystem. NULL when no topic file is staged */
	const char *topics_staging;
	uint32_t group_id;
	uint64_t file_bytes; /* the size of a log file, 0 for the default */
	const uint8_t *kek;  /* RR_KEY_BYTES long, or NULL when the node has no KEK */
} rr_snapshot_install_cfg_t;

/*
 * Make the state of the snapshot at index and term the state of the node:
 * 1. write the marker group_dir/installing and sync it,
 * 2. remove what group_dir holds but vote.mta, put the staged meta.mta there and start the log at
 *    index + 1,
 * 3. move the topic folders from topics_staging into data_dir and the extension folders into
 *    datadir/extensions,
 * 4. sync the folders, delete topics_staging and the staging folder, delete the marker last.
 * A crash before the last step leaves the marker: rr_snapshot_install_recover wipes the node.
 * RR_ERR_CORRUPT when the staging folder has no meta.mta or topics_staging is set and missing
 * (nothing changed then), RR_ERR_IO when a folder cannot be moved (topics_staging must share a
 * filesystem with data_dir, the staging folder with datadir), RR_ERR_INVALID for a path that does
 * not fit. On an error after the marker was written it stays: the caller wipes with the call below.
 */
rr_status_t rr_snapshot_install(const rr_snapshot_install_cfg_t *cfg, uint64_t index,
                                uint64_t term);

/*
 * At start, before the log is opened. When the marker exists, an install was cut short: delete
 * everything in group_dir but vote.mta, every folder in data_dir, datadir/extensions,
 * topics_staging and the staging folder, so the node starts as an empty joiner, and log a WARN.
 * *wiped says whether that happened. It is safe because the install runs only on a node that held
 * no state.
 */
rr_status_t rr_snapshot_install_recover(const rr_snapshot_install_cfg_t *cfg, bool *wiped);

/* The marker is group_dir/installing. */
bool rr_snapshot_install_pending(const rr_snapshot_install_cfg_t *cfg);

#endif
