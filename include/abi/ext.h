#ifndef RR_EXT_H
#define RR_EXT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "abi/rr_ext.h"
#include "core/status.h"

/* The host side of the extension API. The API of an extension is in abi/rr_ext.h. */

#define RR_EXT_MAX 8u

typedef struct rr_ext_spec {
	const char *path; /* absolute */
} rr_ext_spec_t;

/* The text of the settings of one extension: the lines of [ext.<name>] in rr.conf. */
typedef struct rr_ext_item {
	const char *key;
	const char *value;
	unsigned line;
} rr_ext_item_t;

typedef struct rr_ext_section {
	const char *name; /* the part after "ext." */
	unsigned line;
	const rr_ext_item_t *items;
	size_t count;
} rr_ext_section_t;

typedef struct rr_ext_settings {
	const char *base_dir; /* a relative path setting starts here: the data directory */
	const rr_ext_section_t *sections;
	size_t section_count;
	uint64_t memory_pool_bytes; /* size of the memory region of each extension. 0 means 64 MB */
} rr_ext_settings_t;

typedef struct rr_ext_manager rr_ext_manager_t;

/* What one extension holds of the extension memory pool. */
typedef struct rr_ext_mem_stats {
	uint64_t used_bytes;
	uint64_t peak_bytes;
	uint64_t alloc_calls;
	uint64_t denied_calls;
} rr_ext_mem_stats_t;

/* The counters of the extension at index. False when there is none. m may be NULL. */
bool rr_ext_mem_stats(const rr_ext_manager_t *m, size_t index, rr_ext_mem_stats_t *out);

/*
 * Load every extension in order, call its rr_ext_init, and install the log sinks they register.
 * Call it once at startup, before other threads log, and unload after they stop. A file is refused
 * unless it is a regular file, owned by root or by the user of this process, with no write access
 * for group or others, and its SHA-256 equals the digest. A failure logs the reason, unloads what
 * was loaded and returns RR_ERR_NOT_FOUND (cannot open), RR_ERR_DENIED (owner or mode),
 * RR_ERR_CORRUPT (digest), or RR_ERR_INVALID (not loadable, wrong ABI version, a missing export or
 * a failed init or a bad setting, see rr_ext_setting_def_t in abi/rr_ext.h). settings may be NULL
 * when no section exists. A section whose name is not that of a loaded extension is an error, also
 * when no extension is listed. Zero specs and no sections succeed with no manager.
 */
rr_status_t rr_ext_load(const rr_ext_spec_t *specs, size_t count, const rr_ext_settings_t *settings,
                        rr_ext_manager_t **out);

/*
 * Load one more extension while the server runs. Call it from one thread. *m may be NULL: the call
 * then makes the manager, and a failure leaves it NULL. The new extension takes hooks and settings
 * like one from rr_ext_load, but it cannot register a log sink. A failure logs the reason, leaves
 * the loaded extensions as they are and returns the status of rr_ext_load, or RR_ERR_LIMIT when
 * RR_EXT_MAX extensions are loaded. An extension is never removed while the server runs: a
 * running thread may still be in its code.
 */
rr_status_t rr_ext_add(rr_ext_manager_t **m, const rr_ext_spec_t *spec,
                       const rr_ext_settings_t *settings);

/* True when an extension was loaded from this path (the text of the setting). m may be NULL. */
bool rr_ext_has_path(const rr_ext_manager_t *m, const char *path);

/* How many extensions are loaded, and the path of one. NULL past the end. m may be NULL. */
size_t rr_ext_count(const rr_ext_manager_t *m);
const char *rr_ext_path(const rr_ext_manager_t *m, size_t index);

/* Restore the stderr sink, call rr_ext_shutdown of each extension in reverse order, then unload. */
void rr_ext_unload(rr_ext_manager_t *m);

/*
 * Check one value of a setting as rr_ext_load reads it: the type, the range and the choices.
 * base_dir is where a relative path starts. False when the definition or the value is not valid.
 */
bool rr_ext_setting_check(const rr_ext_setting_def_t *def, const char *value, const char *base_dir);

#endif
