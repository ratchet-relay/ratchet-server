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
 * copy of the bytes of meta.mta, and every segment file that the checkpoint needs, each with the
 * number of bytes to send. The index files, the transaction log and node-local files are not
 * listed.
 *
 * It is immutable once built. The owner is the Raft thread, like the server. Memory is charged to
 * RR_MEM_SNAPSHOT: 48 bytes per file plus its path, and the meta copy.
 */

#define RR_SNAPSHOT_FILES_MAX 65536u

typedef struct rr_snapshot_file {
	uint64_t length;   /* bytes to send, from offset 0 */
	uint32_t name_off; /* the path in the name block of the manifest */
	uint16_t name_len; /* without an end mark */
	uint8_t encrypted; /* 1 when dek is set */
	uint8_t dek[RR_KEY_BYTES];
} rr_snapshot_file_t;

typedef struct rr_snapshot {
	uint64_t index;
	uint64_t term;
	uint8_t *meta; /* the bytes of meta.mta at index */
	size_t meta_len;
	rr_snapshot_file_t *files;
	size_t file_count;
	size_t file_cap;
	char *names; /* the paths, one after the other */
	size_t names_len;
	size_t names_cap;
} rr_snapshot_t;

/*
 * Build the manifest for the checkpoint that consensus carries. Raft thread only. *out is zeroed
 * first and needs rr_snapshot_free after every call.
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
 */
rr_status_t rr_snapshot_build(rr_server_t *srv, rr_snapshot_t *out);

/* Zeroes every key and frees the memory. Safe on a zeroed struct. */
void rr_snapshot_free(rr_snapshot_t *s);

/* The path of file i, files[i].name_len bytes, with no end mark. i must be below file_count. */
const char *rr_snapshot_file_name(const rr_snapshot_t *s, size_t i);

#endif
