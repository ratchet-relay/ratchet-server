/* SPDX-License-Identifier: AGPL-3.0-only */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cli_common.h"
#include "cli_profile.h"

typedef struct key_def {
	const char *name;
	uint8_t field;
} key_def_t;

static const key_def_t keys[] = {
    {"host", CLI_FIELD_HOST},       {"port", CLI_FIELD_PORT}, {"cert", CLI_FIELD_CERT},
    {"key", CLI_FIELD_KEY},         {"ca", CLI_FIELD_CA},     {"server_id", CLI_FIELD_SERVER_ID},
    {"timeout", CLI_FIELD_TIMEOUT},
};

bool cli_profile_name_valid(const char *name)
{
	size_t len = name == NULL ? 0 : strlen(name);

	if (len == 0 || len > CLI_PROFILE_NAME_MAX) {
		return false;
	}

	for (size_t i = 0; i < len; i++) {
		char c = name[i];
		bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');

		if (!alnum && (i == 0 || (c != '.' && c != '_' && c != '-'))) {
			return false;
		}
	}

	return true;
}

int cli_profile_dir(const char *name, char *out, size_t cap)
{
	const char *xdg = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");
	int n;

	if (xdg != NULL && xdg[0] == '/') {
		n = snprintf(out, cap, "%s/ratchet/profiles/%s", xdg, name);
	} else if (home != NULL && home[0] == '/') {
		n = snprintf(out, cap, "%s/.config/ratchet/profiles/%s", home, name);
	} else {
		return -1;
	}

	return n > 0 && (size_t) n < cap ? 0 : -1;
}

static char *trim(char *s)
{
	char *end = s + strlen(s);

	while (*s == ' ' || *s == '\t') {
		s++;
	}

	while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) {
		end--;
	}

	*end = '\0';
	return s;
}

/* A path value: an absolute one as it is, a relative one under the profile folder. */
static int take_path(const char *dir, const char *value, char *out)
{
	int n = value[0] == '/' ? snprintf(out, PATH_MAX, "%s", value)
	                        : snprintf(out, PATH_MAX, "%s/%s", dir, value);

	return n > 0 && (size_t) n < PATH_MAX ? 0 : -1;
}

/* One key and its value. Returns NULL, or the reason it is refused. */
static const char *take_value(cli_profile_t *p, const char *dir, uint8_t field, const char *value)
{
	uint64_t v = 0;

	switch (field) {
		case CLI_FIELD_HOST:
			if (strlen(value) > RRC_NODE_HOST_MAX) {
				return "host is longer than 253 bytes (the DNS limit of a name)";
			}

			memcpy(p->host, value, strlen(value) + 1u);
			return NULL;
		case CLI_FIELD_PORT:
			if (cli_parse_u64(value, &v) != 0 || v == 0 || v > UINT16_MAX) {
				return "port must be 1 to 65535";
			}

			p->port = (uint16_t) v;
			return NULL;
		case CLI_FIELD_CERT:
			return take_path(dir, value, p->cert) == 0 ? NULL : "the cert path is too long";
		case CLI_FIELD_KEY:
			return take_path(dir, value, p->key) == 0 ? NULL : "the key path is too long";
		case CLI_FIELD_CA:
			return take_path(dir, value, p->ca) == 0 ? NULL : "the ca path is too long";
		case CLI_FIELD_SERVER_ID:
			if (strlen(value) > RRC_ACL_PRINCIPAL_MAX) {
				return "server_id is longer than 2048 bytes (the SPIFFE limit of an ID)";
			}

			memcpy(p->server_id, value, strlen(value) + 1u);
			return NULL;
		default:
			if (cli_parse_u64(value, &v) != 0 || v == 0 || v > UINT32_MAX / 1000u) {
				return "timeout must be a number of seconds, at least 1";
			}

			p->timeout_ms = (uint32_t) (v * 1000u);
			return NULL;
	}
}

/* One line of the file. Returns NULL, or the reason it is refused. */
static const char *take_line(cli_profile_t *p, const char *dir, char *line)
{
	char *s = trim(line);

	if (s[0] == '\0' || s[0] == '#') {
		return NULL;
	}

	char *eq = strchr(s, '=');

	if (s[0] == '[') {
		return "a profile has no sections";
	}

	if (eq == NULL) {
		return "not a key = value line";
	}

	*eq = '\0';

	const char *name = trim(s);
	const char *value = trim(eq + 1);

	for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
		if (strcmp(name, keys[i].name) != 0) {
			continue;
		}

		if ((p->fields & keys[i].field) != 0) {
			return "the key is set twice";
		}

		if (value[0] == '\0') {
			return "the key has no value";
		}

		p->fields |= keys[i].field;
		return take_value(p, dir, keys[i].field, value);
	}

	return "unknown key (keys: host, port, cert, key, ca, server_id, timeout)";
}

int cli_profile_load(const char *prog, const char *name, cli_profile_t *out, bool *found)
{
	static char dir[PATH_MAX];
	static char line[CLI_PROFILE_LINE_BYTES];
	unsigned number = 0;
	int rc = 0;

	memset(out, 0, sizeof(*out));
	*found = false;

	if (cli_profile_dir(name, dir, sizeof(dir)) != 0 ||
	    snprintf(out->path, sizeof(out->path), "%s/%s", dir, CLI_PROFILE_FILE) >=
	        (int) sizeof(out->path)) {
		fprintf(stderr, "%s: cannot find the profiles folder: set HOME or XDG_CONFIG_HOME\n", prog);
		return -1;
	}

	FILE *f = fopen(out->path, "r");

	if (f == NULL) {
		if (errno == ENOENT) {
			return 0;
		}

		fprintf(stderr, "%s: cannot read the profile %s: %s\n", prog, out->path, strerror(errno));
		return -1;
	}

	*found = true;

	while (rc == 0 && fgets(line, sizeof(line), f) != NULL) {
		size_t len = strlen(line);
		const char *why = NULL;

		number++;

		if (len > 0 && line[len - 1] == '\n') {
			line[len - 1] = '\0';
		} else if (!feof(f)) {
			why = "the line is longer than the longest path";
		}

		if (why == NULL) {
			why = take_line(out, dir, line);
		}

		if (why != NULL) {
			fprintf(stderr, "%s: profile %s, line %u: %s\n", prog, out->path, number, why);
			rc = -1;
		}
	}

	if (rc == 0 && ferror(f)) {
		fprintf(stderr, "%s: cannot read the profile %s\n", prog, out->path);
		rc = -1;
	}

	if (fclose(f) != 0 && rc == 0) {
		fprintf(stderr, "%s: cannot read the profile %s\n", prog, out->path);
		rc = -1;
	}

	return rc;
}
