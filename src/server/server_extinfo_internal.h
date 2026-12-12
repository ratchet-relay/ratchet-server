/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_SERVER_EXTINFO_INTERNAL_H
#define RR_SERVER_EXTINFO_INTERNAL_H

/*
 * The helper commands of rrd that read an extension file without starting the server. They only
 * load the shared object: rr_ext_init is not called. Each returns the exit code of rrd.
 */

/*
 * rrd --extension-info=<module>. Prints "name<TAB>name" and, when the module exports its settings
 * table, one line for each setting: "setting", key, type, secret (0 or 1), min, max, has default
 * (0 or 1), default, choices, separated by tabs. Returns 0, or 1 when the file is not a usable
 * extension.
 */
int rr_extinfo_describe(const char *path);

/*
 * rrd --extension-check=<module> [--config=<file>] [-D <dir>]. Reads the config as the server does
 * and checks each value in [ext.<name>] of the module against the setting it declares. Prints
 * "line N: <key> is not a valid <type> ..." to stderr for each bad value. A setting the module does
 * not declare is not checked. A mistake outside that section is printed as a warning and the
 * section is still checked. Returns 0 when every value is valid, 1 when one is not, the section
 * itself breaks a config rule, or the config or module cannot be read.
 */
int rr_extinfo_check(const char *path, const char *datadir, const char *conf_path);

#endif
