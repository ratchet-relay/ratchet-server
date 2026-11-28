#ifndef RR_EXT_H
#define RR_EXT_H

#include <stddef.h>
#include <stdint.h>

#include "core/status.h"
#include "crypto/crypto.h"

/* The host side of the extension API. The API of an extension is in ext/rr_ext.h. */

#define RR_EXT_MAX 8u

typedef struct rr_ext_spec {
	const char *path; /* absolute */
	uint8_t sha256[RR_SHA256_BYTES];
} rr_ext_spec_t;

typedef struct rr_ext_manager rr_ext_manager_t;

/*
 * Load every extension in order, call its rr_ext_init, and install the log sinks they register.
 * Call it once at startup, before other threads log, and unload after they stop. A file is refused
 * unless it is a regular file, owned by root or by the user of this process, with no write access
 * for group or others, and its SHA-256 equals the digest. A failure logs the reason, unloads what
 * was loaded and returns RR_ERR_NOT_FOUND (cannot open), RR_ERR_DENIED (owner or mode),
 * RR_ERR_CORRUPT (digest), or RR_ERR_INVALID (not loadable, wrong ABI version, a missing export or
 * a failed init). Zero specs succeed with no manager.
 */
rr_status_t rr_ext_load(const rr_ext_spec_t *specs, size_t count, rr_ext_manager_t **out);

/* Restore the stderr sink, call rr_ext_shutdown of each extension in reverse order, then unload. */
void rr_ext_unload(rr_ext_manager_t *m);

#endif
