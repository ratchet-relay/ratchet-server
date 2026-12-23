/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_SNAPSHOT_H
#define RR_SNAPSHOT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/server/server.h"

/*
 * The manifest of a snapshot for a joiner: the state of the last checkpoint (index and term), a
 * copy of the bytes of meta.mta, every segment file that the checkpoint needs, each with the
 * number of bytes to send, and the replicated extension files as they were at the checkpoint
 * (topic blobs and global files, staged by hard link). The index files, the transaction log and
 * node-local files are not listed.
 *
 * It is immutable once built. The owner is the Raft thread, like the server. Memory is charged to
 * RR_MEM_SNAPSHOT: 56 bytes per file plus its path, and the meta copy.
 *
 * The stream that a joiner reads is one run of bytes, all integers little-endian:
 *   head (RR_SNAPSHOT_HEAD_BYTES): magic, version, index, term, meta length, file count, group id,
 *     CRC32C of the 40 bytes before it
 *   the meta.mta bytes
 *   for each file: a record, then the file bytes (length of them):
 *     u16 path length, the path, u64 length, u8 flags, the 32-byte DEK when the encrypted flag is
 *     set
 * A staged file (extensions/<ext>/topics/<id>/state.ext, extensions/<ext>/global/<name>) is sent as
 * it is on disk. A sealed one has both flags set and carries the unwrapped key of its wrapped key,
 * so a joiner with another KEK can wrap it again. Its path is relative to the staged folder, not
 * to the data directory.
 */

#define RR_SNAPSHOT_FILES_MAX 65536u
#define RR_SNAPSHOT_MAGIC 0x4e535252u /* "RRSN" */
#define RR_SNAPSHOT_VERSION 1u
#define RR_SNAPSHOT_HEAD_BYTES 44u

#define RR_SNAPSHOT_FILE_ENCRYPTED 1u /* dek is set */
#define RR_SNAPSHOT_FILE_STAGED 2u    /* an extension file from the staged folder */

typedef struct rr_snapshot_file {
	uint64_t length;     /* bytes to send, from offset 0 */
	uint64_t stream_off; /* where the record of the file starts in the stream */
	uint32_t name_off;   /* the path in the name block of the manifest */
	uint16_t name_len;   /* without an end mark */
	uint8_t flags;       /* RR_SNAPSHOT_FILE_* */
	uint8_t dek[RR_KEY_BYTES];
} rr_snapshot_file_t;

typedef struct rr_snapshot {
	uint32_t group_id; /* in the head, so a joiner of another group refuses the stream */
	uint64_t index;
	uint64_t term;
	uint8_t *meta; /* the bytes of meta.mta at index */
	size_t meta_len;
	uint64_t stream_len; /* the size of the whole stream */
	rr_snapshot_file_t *files;
	size_t file_count;
	size_t file_cap;
	char *names; /* the paths, one after the other */
	size_t names_len;
	size_t names_cap;
} rr_snapshot_t;

/*
 * Build the manifest for the checkpoint that consensus carries in the data group group_id (see
 * server.h for an id that is not open here). Raft thread only. *out is zeroed first and needs
 * rr_snapshot_free after every call.
 *
 * The path of a file is <topic>/<partition>/<base>.prt, relative to the data directory. The active
 * file of a partition is sent up to the length that the checkpoint recorded, even when it grew or
 * rolled since. A file that started after the checkpoint is left out.
 *
 * RR_ERR_NOT_FOUND when no checkpoint is the snapshot yet, RR_ERR_CONFLICT when meta.mta is not at
 * the snapshot index, RR_ERR_CORRUPT for a missing or short file, a bad header or a length that was
 * not recorded, RR_ERR_INVALID when an encrypted file has no KEK, RR_ERR_CRYPTO for a wrong KEK,
 * RR_ERR_LIMIT above RR_SNAPSHOT_FILES_MAX files. Every failure of the state is logged at ERROR
 * with the topic and partition.
 *
 * RR_ERR_CONFLICT, logged at WARN with the oldest transaction, while the checkpoint holds a
 * prepared transaction: its payload is in the log only, which a joiner does not get. The build
 * works again at the first checkpoint that holds none.
 */
rr_status_t rr_snapshot_build(rr_server_t *srv, uint32_t group_id, rr_snapshot_t *out);

/* Zeroes every key and frees the memory. Safe on a zeroed struct. */
void rr_snapshot_free(rr_snapshot_t *s);

/* The path of file i, files[i].name_len bytes, with no end mark. i must be below file_count. */
const char *rr_snapshot_file_name(const rr_snapshot_t *s, size_t i);

/*
 * Copy the stream from offset into buf, up to cap bytes, across parts. *len is the byte count and
 * *last is true when the copy reaches the end. An offset at the end gives 0 bytes and *last true;
 * above the end it is RR_ERR_INVALID. The files are read from the data directory with pread.
 * RR_ERR_CORRUPT, logged at ERROR with the path, for a file that is gone or shorter than listed.
 * Raft thread only.
 */
rr_status_t rr_snapshot_read(rr_server_t *srv, const rr_snapshot_t *s, uint64_t offset,
                             uint8_t *buf, size_t cap, size_t *len, bool *last);

/*
 * The manifest that the server holds for the current snapshot index. It is built at the first call,
 * and built again when the snapshot index has moved (a transfer in progress restarts then: the
 * caller compares the index of the returned manifest). While it is held, the retention step does
 * not delete a file that it lists. The pointer is valid until the next acquire or release. Raft
 * thread only. Errors are those of rr_snapshot_build.
 */
rr_status_t rr_snapshot_acquire(rr_server_t *srv, uint32_t group_id, const rr_snapshot_t **out);

/* Free the held manifest and lift the pin. Safe when none is held. */
void rr_snapshot_release(rr_server_t *srv, uint32_t group_id);

#endif
