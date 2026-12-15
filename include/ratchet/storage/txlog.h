/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_TXLOG_H
#define RR_TXLOG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/format/txlog_entry.h"

/*
 * The transaction log of one consensus group. It is the replicated log: every entry has an index
 * (from 1, no gaps), a term (never decreasing) and a kind. One thread owns a log.
 *
 * Files: <dir>/log-<first index, 20 digits>.bin. Each file is a 128-byte file header, then one
 * block per entry (see format/txlog_entry.h). A file has its own data key, wrapped by the KEK.
 * A file reserves file_bytes when it is made, and bytes after the last entry are zero. An append
 * rolls to a new file when the entry would not fit. A full disk returns RR_ERR_NOSPACE.
 *
 * Durability: append writes but does not sync. rr_txlog_sync makes every appended entry durable
 * with one fsync per dirty file, which is the group commit.
 *
 * The synced mark, <dir>/synced.mta (see format/synced_mark.h), records an index that a sync
 * reached. Open takes the higher of it and synced_through, so damage to a synced last entry is
 * found when the checkpoint is older. A cut below the mark writes the mark down first.
 */
typedef struct rr_txlog rr_txlog_t;

#define RR_TXLOG_FILE_BYTES_DEFAULT (256u * 1024u * 1024u)

typedef struct rr_txlog_config {
	const char *dir; /* made if missing; its parent must exist. At most 480 bytes */
	uint32_t group_id;
	uint64_t file_bytes;     /* reserved per file, 0 means the default */
	uint64_t synced_through; /* every entry up to it was synced before; 0 means unknown */
	const uint8_t *kek;      /* RR_KEY_BYTES long. NULL means no encryption */
} rr_txlog_config_t;

/*
 * Open or create. Recovery reads every file: a torn last entry is cut off, a torn new file is
 * removed, unless the entry or the file starts at or below synced_through: that is damage to
 * synced data and returns RR_ERR_CORRUPT with no byte changed. A log that ends below the synced
 * mark, or a damaged mark, is RR_ERR_CORRUPT too. Damage anywhere else, a gap between files, or
 * another group id returns an error. All entries that survive are synced before open returns. The
 * kek must be given exactly when the files are encrypted, else RR_ERR_INVALID. A wrong KEK returns
 * RR_ERR_CRYPTO.
 */
rr_status_t rr_txlog_open(const rr_txlog_config_t *cfg, rr_txlog_t **out);
void rr_txlog_close(rr_txlog_t *log);

/*
 * Start a log at a snapshot: the folder must hold no log file (else RR_ERR_CONFLICT). The result
 * is an empty log with first index index + 1, last index index and last term term, which is the
 * term of entry index. Index and term must not be 0. A later open finds the same state.
 */
rr_status_t rr_txlog_install(const rr_txlog_config_t *cfg, uint64_t index, uint64_t term);

/* A new log has first index 1 and last index 0. The log is empty when first is above last. */
uint64_t rr_txlog_first_index(const rr_txlog_t *log);
uint64_t rr_txlog_last_index(const rr_txlog_t *log);
uint64_t rr_txlog_last_term(const rr_txlog_t *log); /* 0 when the log was never written */
/*
 * The term of the entry before the first one, when the first file records it (a log that
 * rr_txlog_install started). 0 otherwise: then that entry is in the log or never existed.
 */
uint64_t rr_txlog_base_term(const rr_txlog_t *log);
/* The last index that a successful sync made durable. */
uint64_t rr_txlog_synced_index(const rr_txlog_t *log);
/* Bytes in use in the newest file, file header included. The rest of the file is reserved. */
uint64_t rr_txlog_active_bytes(const rr_txlog_t *log);
/*
 * Any thread: the files of the log times txlog_file_bytes, an upper bound of its disk space (an
 * older file is cut to its size at a roll).
 */
uint64_t rr_txlog_reserved_bytes(const rr_txlog_t *log);
/* The files of the log. Each one stays open. */
size_t rr_txlog_file_count(const rr_txlog_t *log);

/*
 * Append entries. They get the indexes last + 1 and up. The caller's index and group id are
 * ignored. A term below the last term, a bad kind, or a payload above RR_TXLOG_ENTRY_MAX_BYTES
 * returns RR_ERR_INVALID before anything is written. RR_ERR_NOSPACE when a new file found the disk
 * full before any entry was written: the log is unchanged and takes the append again. After any
 * other I/O error the log is unusable.
 */
rr_status_t rr_txlog_append(rr_txlog_t *log, const rr_txlog_entry_t *entries, size_t count,
                            uint64_t *first_index);

rr_status_t rr_txlog_sync(rr_txlog_t *log);

/*
 * Record the synced index in the synced mark, with committed (an index the caller knows was
 * committed) capped at the synced index, and sync the mark. The committed index of the mark never
 * goes down here. A no-op when the mark holds both already. One small write and one fsync. After
 * an I/O error the log is unusable.
 */
rr_status_t rr_txlog_mark_synced(rr_txlog_t *log, uint64_t committed);
/* rr_txlog_mark_synced(log, committed) would write the mark. */
bool rr_txlog_mark_due(const rr_txlog_t *log, uint64_t committed);
/* The index the synced mark holds, 0 when there is none. */
uint64_t rr_txlog_marked_index(const rr_txlog_t *log);
/* The committed index the synced mark holds, 0 when there is none. At most the marked index. */
uint64_t rr_txlog_marked_committed(const rr_txlog_t *log);
/*
 * Read the synced mark of the log in dir without opening the log. *seq and *synced_index are 0
 * when there is no mark. RR_ERR_CORRUPT for a damaged mark or one of another group.
 */
rr_status_t rr_txlog_mark_load(const char *dir, uint32_t group_id, uint64_t *seq,
                               uint64_t *synced_index);

/* A read buffer that many reads reuse. Start with all zero and free it with the call below. */
typedef struct rr_txlog_buf {
	uint8_t *data;
	size_t cap;
} rr_txlog_buf_t;

void rr_txlog_buf_free(rr_txlog_buf_t *buf);

/*
 * Read one entry. The payload points into buf and stays valid until the next read with buf.
 * RR_ERR_NOT_FOUND when the index is outside first..last. Reading in index order is cheap.
 */
rr_status_t rr_txlog_read(rr_txlog_t *log, uint64_t index, rr_txlog_buf_t *buf,
                          rr_txlog_entry_t *out);

/*
 * A lower bound of the payload bytes of entry index, from its block header alone: one small read,
 * no decrypt, and the header is not verified. A caller may stop before an entry this large, but
 * must read the entry to trust anything about it. RR_ERR_NOT_FOUND outside first..last.
 */
rr_status_t rr_txlog_payload_at_least(rr_txlog_t *log, uint64_t index, uint64_t *bytes);

/*
 * Remove the entries from from_index on. It is a no-op above the last index. RR_ERR_INVALID below
 * the first index, and when it would empty a log that was compacted (the last term would be lost).
 * The cut zeroes the file from an entry boundary, so no entry is ever rewritten. A synced mark
 * at or above from_index is written down to from_index - 1 (its committed index too) and synced
 * before the cut.
 */
rr_status_t rr_txlog_truncate_suffix(rr_txlog_t *log, uint64_t from_index);

/*
 * Delete whole files in which every entry is below index, oldest first, while the files that stay
 * hold at least retain_bytes. The last file is always kept. The first index moves to the start of
 * the first file that is left, which can be below index. *total_bytes (may be NULL) is the size of
 * the log files in use after the delete. rr_txlog_drop_before is the same with retain_bytes 0.
 */
rr_status_t rr_txlog_compact(rr_txlog_t *log, uint64_t index, uint64_t retain_bytes,
                             uint64_t *total_bytes);
rr_status_t rr_txlog_drop_before(rr_txlog_t *log, uint64_t index);

#endif
