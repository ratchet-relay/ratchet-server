/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_FILE_H
#define RR_FILE_H

#include <stddef.h>
#include <stdint.h>

#include <stdbool.h>

#include "ratchet/core/status.h"

/* A file handle. The caller owns the struct. One thread uses a handle at a time. */
typedef struct rr_file {
	int fd;
} rr_file_t;

#define RR_FILE_READ 1u
#define RR_FILE_WRITE 2u
#define RR_FILE_CREATE 4u
#define RR_FILE_EXCL 8u

/*
 * New files get mode 0600. RR_FILE_EXCL fails when the file exists. RR_ERR_NOSPACE when a new file
 * finds the disk or quota full.
 */
rr_status_t rr_file_open(const char *path, unsigned flags, rr_file_t *out);
void rr_file_close(rr_file_t *f);

/* Write all of buf or fail. RR_ERR_NOSPACE when the disk or quota is full: part may be written. */
rr_status_t rr_file_pwrite(const rr_file_t *f, const void *buf, size_t len, uint64_t off);

/* Read until len bytes or end of file. *nread is the byte count read. */
rr_status_t rr_file_pread(const rr_file_t *f, void *buf, size_t len, uint64_t off, size_t *nread);

/* Flush data to stable storage. On macOS this uses F_FULLFSYNC. */
rr_status_t rr_file_sync(const rr_file_t *f);

/* Start writing [off, off + len) to the disk without waiting for it. Linux only: elsewhere RR_OK.
 */
rr_status_t rr_file_writeback(const rr_file_t *f, uint64_t off, uint64_t len);
rr_status_t rr_file_size(const rr_file_t *f, uint64_t *out);

typedef struct rr_file_info {
	uint64_t size;
	uint32_t mode; /* permission bits only, as in chmod */
	bool regular;
	uint32_t uid; /* owner */
} rr_file_info_t;

rr_status_t rr_file_info(const rr_file_t *f, rr_file_info_t *out);
/* The user id this process runs as. */
uint32_t rr_process_euid(void);

rr_status_t rr_file_truncate(const rr_file_t *f, uint64_t len);

/*
 * Reserve disk space and make the file at least len bytes, zero filled. It is a no-op when the file
 * is already that long. RR_ERR_NOSPACE when the disk or quota is full. Never makes a sparse file.
 */
rr_status_t rr_file_prealloc(const rr_file_t *f, uint64_t len);
rr_status_t rr_file_unlink(const char *path);

/*
 * Take an exclusive lock on the open file without waiting. RR_ERR_EXISTS when another open file
 * description holds it, in this process or in another. The lock lasts until the file is closed or
 * the process ends. The file must be opened for reading or writing.
 */
rr_status_t rr_file_lock_try(const rr_file_t *f);

/* Whether a and b are open on the same file, by whatever path or name each was opened. */
rr_status_t rr_file_same(const rr_file_t *a, const rr_file_t *b, bool *same);

/* The id of this process. */
uint32_t rr_process_id(void);

/* Replace to with from in one atomic step. Sync the folder to make the rename durable. */
rr_status_t rr_file_rename(const char *from, const char *to);

/* Make link_path a second name of the file existing. RR_ERR_EXISTS when link_path is taken. */
rr_status_t rr_file_link(const char *existing, const char *link_path);

#endif
