#ifndef RR_DIR_H
#define RR_DIR_H

#include "core/status.h"

/*
 * New directories get mode 0700. It is not an error when the directory exists.
 * rr_dir_create_all also creates the missing parents, like mkdir -p. Path of 1,023 bytes at most.
 */
rr_status_t rr_dir_create(const char *path);
rr_status_t rr_dir_create_all(const char *path);
rr_status_t rr_dir_remove(const char *path);

/* Make the directory entries (new, removed or renamed files) durable. */
rr_status_t rr_dir_sync(const char *path);

typedef rr_status_t (*rr_dir_visit_fn)(const char *name, void *ctx);

/* Call fn for every entry except "." and "..". Stops at the first status that is not RR_OK. */
rr_status_t rr_dir_list(const char *path, rr_dir_visit_fn fn, void *ctx);

#endif
