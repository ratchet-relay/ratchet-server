/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_CONFIG_DIFF_H
#define RR_CONFIG_DIFF_H

#include <stdbool.h>
#include <stddef.h>

#include "ratchet/config/config.h"

#define RR_CONFIG_VALUE_TEXT_MAX 256u

typedef enum rr_config_reload_class {
	RR_RELOAD_RESTART = 0, /* the running server keeps the old value until a restart */
	RR_RELOAD_LIVE         /* the server applies it at run time */
} rr_config_reload_class_t;

/* One setting that differs between two configs. */
typedef struct rr_config_change {
	char section[RR_EXT_SECTION_NAME_MAX + 8];
	char name[RR_EXT_KEY_MAX];
	rr_config_reload_class_t cls;
	char old_value[RR_CONFIG_VALUE_TEXT_MAX];
	char new_value[RR_CONFIG_VALUE_TEXT_MAX];
} rr_config_change_t;

/* Whether a setting of the file can change at run time. Unknown names are RR_RELOAD_RESTART. */
rr_config_reload_class_t rr_config_reload_class(const char *section, const char *name);

/*
 * Compare every setting of the file, and the [ext.<name>] items, and write the ones that differ to
 * out, at most max. Returns the number found (it may be above max: the extra are not written).
 * A change is found on the stored values. The values in out are text for the log: a text that does
 * not fit is cut and ends in "...". The files hold no secret that this text could expose: a setting
 * that holds a key or a password must never be added to the file.
 */
size_t rr_config_diff(const rr_config_t *old_cfg, const rr_config_t *new_cfg,
                      rr_config_change_t *out, size_t max);

/* How many settings the file has, and the section and name of one. For tests of the table. */
size_t rr_config_key_count(void);
bool rr_config_key_name(size_t index, const char **section, const char **name);

#endif
