/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_CLI_PROFILE_H
#define RR_CLI_PROFILE_H

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>

#include "ratchet/client/rr_client.h"

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* Our own limit, not a standard one: the name is one folder name under the profiles folder. */
#define CLI_PROFILE_NAME_MAX 64u
#define CLI_PROFILE_DEFAULT "default"
#define CLI_PROFILE_FILE "profile.conf"
/* The longest line of a profile, its end included: a path value plus its key and spaces. */
#define CLI_PROFILE_LINE_BYTES (PATH_MAX + 64u)

/* Keys of a profile and connection options, as bits. */
enum {
	CLI_FIELD_HOST = 1u << 0,
	CLI_FIELD_PORT = 1u << 1,
	CLI_FIELD_CERT = 1u << 2,
	CLI_FIELD_KEY = 1u << 3,
	CLI_FIELD_CA = 1u << 4,
	CLI_FIELD_SERVER_ID = 1u << 5,
	CLI_FIELD_TIMEOUT = 1u << 6
};

/* A profile file as read. Paths are absolute: a relative one starts at the profile folder. */
typedef struct cli_profile {
	char path[PATH_MAX]; /* the profile.conf that was read */
	char host[RRC_NODE_HOST_MAX + 1];
	char cert[PATH_MAX];
	char key[PATH_MAX];
	char ca[PATH_MAX];
	char server_id[RRC_ACL_PRINCIPAL_MAX + 1];
	uint32_t timeout_ms;
	uint16_t port;
	uint8_t fields; /* CLI_FIELD_* bits of the keys the file sets */
} cli_profile_t;

/* 1 to CLI_PROFILE_NAME_MAX bytes of letters, digits . _ -, starting with a letter or a digit. */
bool cli_profile_name_valid(const char *name);

/*
 * The folder of a profile: $XDG_CONFIG_HOME/ratchet/profiles/NAME, or
 * $HOME/.config/ratchet/profiles/NAME when XDG_CONFIG_HOME is unset or not absolute.
 * Returns 0, or -1 when neither variable is usable or the path does not fit.
 */
int cli_profile_dir(const char *name, char *out, size_t cap);

/*
 * Read the profile.conf of a profile. *found is false, with a return of 0, when the file does not
 * exist. Any other failure prints the reason to stderr and returns -1.
 */
int cli_profile_load(const char *prog, const char *name, cli_profile_t *out, bool *found);

#endif
