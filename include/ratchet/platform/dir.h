/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_DIR_H
#define RR_DIR_H

#include "ratchet/core/status.h"

/*
 * New directories get mode 0700. It is not an error when the directory exists.
 * rr_dir_create_all also creates the missing parents, like mkdir -p. Path of 1,023 bytes at most.
 */
rr_status_t rr_dir_create(const char *path);
rr_status_t rr_dir_create_all(const char *path);
rr_status_t rr_dir_remove(const char *path);

/* Make the directory entries (new, removed or renamed files) durable. */
rr_status_t rr_dir_sync(const char *path);

typedef enum rr_path_kind {
	RR_PATH_FILE = 1, /* a regular file */
	RR_PATH_DIR = 2,  /* a directory */
	RR_PATH_OTHER = 3 /* a symbolic link or anything else */
} rr_path_kind_t;

/* The kind of the entry itself: a symbolic link is RR_PATH_OTHER. RR_ERR_NOT_FOUND when absent. */
rr_status_t rr_path_kind(const char *path, rr_path_kind_t *kind);

typedef rr_status_t (*rr_dir_visit_fn)(const char *name, void *ctx);

/* Call fn for every entry except "." and "..". Stops at the first status that is not RR_OK. */
rr_status_t rr_dir_list(const char *path, rr_dir_visit_fn fn, void *ctx);

#endif
