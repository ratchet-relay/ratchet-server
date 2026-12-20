/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_TXLOG_READER_H
#define RR_TXLOG_READER_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/format/txlog_entry.h"

/*
 * A read-only handle on the files of a transaction log (see storage/txlog.h). It shares nothing
 * with the rr_txlog_t that appends to the same folder: it has its own files, keys and position.
 * One thread owns a reader; it may run beside the appender on another thread.
 *
 * The caller reads only an index it knows the log synced, and that is still above every
 * compaction. A truncate never cuts such an entry, so the reader caches no state that a truncate
 * could make stale. Before a snapshot install replaces the log, close the reader.
 *
 * Reading in index order is cheap. Any other read lists the folder once and walks the block
 * headers of the file from its start.
 */
typedef struct rr_txlog_reader rr_txlog_reader_t;

/*
 * No file is opened here. dir is at most 480 bytes. kek is RR_KEY_BYTES long, or NULL for a log
 * without encryption; the reader keeps a copy and clears it at close.
 */
rr_status_t rr_txlog_reader_open(const char *dir, uint32_t group_id, const uint8_t *kek,
                                 rr_txlog_reader_t **out);
void rr_txlog_reader_close(rr_txlog_reader_t *r);

/*
 * Read entry index into buf and check it as rr_txlog_read does. The payload points into buf, and
 * *used is the number of bytes of buf the entry took. When cap is too small the result is
 * RR_ERR_INVALID and *used holds the bytes needed. RR_ERR_NOT_FOUND when no file holds the index.
 * A kek given for a log without encryption, or the reverse, is RR_ERR_INVALID; a wrong kek is
 * RR_ERR_CRYPTO; damage is RR_ERR_CORRUPT.
 */
rr_status_t rr_txlog_reader_read(rr_txlog_reader_t *r, uint64_t index, uint8_t *buf, size_t cap,
                                 size_t *used, rr_txlog_entry_t *out);

#endif
