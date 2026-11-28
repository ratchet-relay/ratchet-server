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
} rr_ext_settings_t;

typedef struct rr_ext_manager rr_ext_manager_t;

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

/* Restore the stderr sink, call rr_ext_shutdown of each extension in reverse order, then unload. */
void rr_ext_unload(rr_ext_manager_t *m);

/*
 * Check one value of a setting as rr_ext_load reads it: the type, the range and the choices.
 * base_dir is where a relative path starts. False when the definition or the value is not valid.
 */
bool rr_ext_setting_check(const rr_ext_setting_def_t *def, const char *value, const char *base_dir);

#endif
