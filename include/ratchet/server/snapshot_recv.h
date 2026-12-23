/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_SNAPSHOT_RECV_H
#define RR_SNAPSHOT_RECV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/storage/metafile.h"

/*
 * The joiner side of the snapshot stream (see snapshot.h for the format): a parser that takes the
 * chunks in order, checks every field before it acts on it, and writes the files into a staging
 * folder dir and a folder topics for the segment files:
 *   dir/meta.mta                                       the checkpoint
 *   topics/<topic>/<partition>/<base>.prt              segment files
 *   dir/extensions/...                                 staged extension files, same path as sent
 * A chunk may end anywhere. Memory is one buffer of 64 KB and the loaded meta.mta; nothing is
 * allocated for each file, and one file is open at a time.
 *
 * Keys: a key in the stream is the plain key of the leader. The receiver wraps it under the kek of
 * this node as soon as the head of the file is in (segment header, or the wrapped key of a staged
 * file), so no plain key is ever written. A file that is encrypted needs a kek, else
 * RR_ERR_INVALID. A segment must have the topic and base of its path, and its encryption flag must
 * match the topic and the record. A staged file must have a good head and CRC.
 *
 * One thread owns a receiver. After an error other than RR_ERR_CONFLICT the receiver is failed and
 * every later feed returns the same status: the caller wipes the folder and starts again from
 * offset 0 (a new receiver).
 */
typedef struct rr_snapshot_recv rr_snapshot_recv_t;

/*
 * Delete dir and topics and everything in them, then make both. dir is at most
 * RR_SNAPSHOT_RECV_DIR_MAX bytes and topics at most RR_SNAPSHOT_RECV_TOPICS_MAX; a NULL topics is
 * dir/topics. The install moves the topic folders with a rename, so topics is on the filesystem
 * where they will stay. kek is RR_KEY_BYTES long or NULL (this node has no KEK).
 */
#define RR_SNAPSHOT_RECV_DIR_MAX 400u
#define RR_SNAPSHOT_RECV_TOPICS_MAX 600u

rr_status_t rr_snapshot_recv_open(const char *dir, const char *topics, uint32_t group_id,
                                  const uint8_t *kek, rr_snapshot_recv_t **out);

/* Close the open file and free the memory. The folder stays. Safe on NULL. */
void rr_snapshot_recv_close(rr_snapshot_recv_t *r);

/* Delete dir and everything in it. A missing folder is not an error. */
void rr_snapshot_recv_wipe(const char *dir);

/*
 * Take the bytes of the stream that start at offset. RR_ERR_CONFLICT when offset is not
 * rr_snapshot_recv_next_offset (nothing changed: answer the leader with that offset).
 * RR_ERR_CORRUPT for a bad stream (also bytes after the end, and last set before the end),
 * RR_ERR_INVALID for an encrypted file without a KEK, a group id of another group, or a folder name
 * that does not fit, RR_ERR_LIMIT for too many files, RR_ERR_NOMEM, RR_ERR_IO or RR_ERR_NOSPACE for
 * the disk. Every error except CONFLICT is logged at ERROR.
 */
rr_status_t rr_snapshot_recv_feed(rr_snapshot_recv_t *r, uint64_t offset, const uint8_t *chunk,
                                  size_t len, bool last);

uint64_t rr_snapshot_recv_next_offset(const rr_snapshot_recv_t *r);

/* True when the whole stream is in and every file is closed. */
bool rr_snapshot_recv_done(const rr_snapshot_recv_t *r);

/* The snapshot index and term from the head (0 before the head is complete). */
uint64_t rr_snapshot_recv_index(const rr_snapshot_recv_t *r);
uint64_t rr_snapshot_recv_term(const rr_snapshot_recv_t *r);

/* The loaded checkpoint, valid once the meta is complete (NULL before) and until close. */
const rr_meta_t *rr_snapshot_recv_meta(const rr_snapshot_recv_t *r);

/*
 * Check the finished topic folders in topics against their checkpoint: every partition of every
 * topic has files
 * that follow each other from the first base, every block passes its tag and CRC (read with kek for
 * an encrypted topic), the offsets end at next_offsets, and the open file has the recorded length.
 * RR_ERR_CORRUPT for a mismatch, RR_ERR_INVALID for an encrypted topic and no kek. Logged at ERROR
 * with the topic and partition. Reads every byte of every segment file.
 */
rr_status_t rr_snapshot_verify(const char *topics, const rr_meta_t *meta, const uint8_t *kek);

#endif
