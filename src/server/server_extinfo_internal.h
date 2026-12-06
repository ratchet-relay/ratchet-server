/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_SERVER_EXTINFO_INTERNAL_H
#define RR_SERVER_EXTINFO_INTERNAL_H

/*
 * The helper commands of rrd that read an extension file without starting the server. They only
 * load the shared object: rr_ext_init is not called. Each returns the exit code of rrd.
 */

/*
 * rrd --extension-info <module>. Prints "name<TAB>name" and, when the module exports its settings
 * table, one line for each setting: "setting", key, type, secret (0 or 1), min, max, has default
 * (0 or 1), default, choices, separated by tabs. Returns 0, or 1 when the file is not a usable
 * extension.
 */
int rr_extinfo_describe(const char *path);

/*
 * rrd --extension-check <module> <key> <value>. Returns 0 when the value is valid for the setting
 * as the server reads it, 1 when it is not (the reason goes to stderr) and 2 when the extension
 * declares no such setting.
 */
int rr_extinfo_check(const char *path, const char *key, const char *value);

#endif
