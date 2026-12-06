/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_EXT_H
#define RR_EXT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/abi/rr_ext.h"
#include "ratchet/core/status.h"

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

#define RR_EXT_SEAL_OVERHEAD_MAX 1024u

/*
 * Seals and opens the local files of an extension. seal writes len + overhead bytes to out. open
 * reads in_len bytes and writes in_len - overhead bytes to out. aad is authenticated, not stored.
 * Both return 0 on success. open returns not 0 for a wrong key, a changed file or in_len below
 * overhead. They may run on any thread. The struct is copied at load: ctx must stay valid until
 * the extension is unloaded.
 */
typedef struct rr_ext_seal {
	void *ctx;
	size_t overhead; /* 1 to RR_EXT_SEAL_OVERHEAD_MAX */
	int (*seal)(void *ctx, const void *aad, size_t aad_len, const void *in, size_t len, void *out);
	int (*open)(void *ctx, const void *aad, size_t aad_len, const void *in, size_t in_len,
	            void *out);
} rr_ext_seal_t;

typedef struct rr_ext_settings {
	const char *base_dir; /* a relative path setting starts here: the data directory */
	const rr_ext_section_t *sections;
	size_t section_count;
	uint64_t memory_pool_bytes; /* size of the memory region of each extension. 0 means 64 MB */
	const rr_ext_seal_t *seal;  /* NULL: local files are plain. Else every local file is sealed */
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

typedef enum rr_ext_setting_change {
	RR_EXT_SETTING_CHANGE_NO_EXT,  /* no loaded extension has this name */
	RR_EXT_SETTING_CHANGE_UNKNOWN, /* the extension declared no setting with this key */
	RR_EXT_SETTING_CHANGE_RESTART, /* declared without RR_EXT_SETTING_LIVE */
	RR_EXT_SETTING_CHANGE_INVALID, /* live, and the value fails its type, range or choices */
	RR_EXT_SETTING_CHANGE_LIVE     /* live, and the value is valid */
} rr_ext_setting_change_t;

/*
 * Classify a new value of [ext.<ext>] key for a reload. The manager is not changed. Call it from
 * the thread that loads extensions. base_dir is where a relative path starts.
 */
rr_ext_setting_change_t rr_ext_setting_change(const rr_ext_manager_t *m, const char *ext,
                                              const char *key, const char *value,
                                              const char *base_dir);

/*
 * Apply new values of live settings of one extension, all or nothing. Call it from the thread that
 * loads extensions. It checks every item (declared live, valid for its type, range and choices):
 * RR_ERR_INVALID and no change when one fails. It stores the new values, then calls
 * on_settings_changed. A non-zero code from the hook puts the old values back and returns
 * RR_ERR_DENIED. RR_ERR_NOT_FOUND: no loaded extension has this name. old_value is for the hook.
 */
rr_status_t rr_ext_settings_apply(rr_ext_manager_t *m, const char *ext,
                                  const rr_ext_setting_change_item_t *items, size_t count,
                                  const char *base_dir);

#endif
