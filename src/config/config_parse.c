/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "config_parse_internal.h"

/* A line holds a name and a value. The longest value is a SPIFFE ID, RR_SPIFFE_ID_MAX bytes. */
#define LINE_MAX_BYTES (RR_SPIFFE_ID_MAX + 256u)
#define SECTION_MAX_BYTES 80u
#define EXT_PREFIX "ext."
#define EXT_PREFIX_LEN 4u

typedef struct parser {
	rr_config_t *cfg;
	char section[SECTION_MAX_BYTES];
	rr_ext_section_config_t *ext; /* the open [ext.<name>] section, or NULL */
	const char *only_ext;         /* read only [ext.<only_ext>], or NULL for the whole file */
	bool skip;                    /* only_ext is set and this line is outside that section */
	bool partitions_set;
	bool encryption_set;
	unsigned line;
	char *err;
	size_t err_len;
} parser_t;

static rr_status_t fail(const parser_t *p, const char *msg, const char *what)
{
	snprintf(p->err, p->err_len, "line %u: %s%s%s", p->line, msg, what[0] != '\0' ? ": " : "",
	         what);
	return RR_ERR_INVALID;
}

static char *trim(char *s)
{
	while (*s == ' ' || *s == '\t' || *s == '\r') {
		s++;
	}

	char *e = s + strlen(s);

	while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) {
		e--;
	}

	*e = '\0';
	return s;
}

static bool name_chars(const char *s, size_t max)
{
	size_t len = strlen(s);

	if (len == 0 || len >= max) {
		return false;
	}

	for (size_t i = 0; i < len; i++) {
		if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '_')) {
			return false;
		}
	}

	return true;
}

/* [ext.<name>]: find the section of that name or open a new one. */
static rr_status_t open_ext_section(parser_t *p, const char *name)
{
	rr_config_t *cfg = p->cfg;

	if (!name_chars(name, RR_EXT_SECTION_NAME_MAX)) {
		return fail(p, "an extension name has 1 to 63 characters of a-z, 0-9 and _", name);
	}

	for (uint32_t i = 0; i < cfg->ext_section_count; i++) {
		if (strcmp(cfg->ext_sections[i].name, name) == 0) {
			p->ext = &cfg->ext_sections[i];
			return RR_OK;
		}
	}

	if (cfg->ext_section_count == RR_EXTENSIONS_MAX) {
		return fail(p, "too many extension sections", name);
	}

	rr_ext_section_config_t *sec = &cfg->ext_sections[cfg->ext_section_count++];

	snprintf(sec->name, sizeof(sec->name), "%s", name);
	sec->line = p->line;
	p->ext = sec;
	return RR_OK;
}

static rr_status_t apply_ext_item(parser_t *p, const char *name, const char *value)
{
	rr_ext_section_config_t *sec = p->ext;

	if (!name_chars(name, RR_EXT_KEY_MAX)) {
		return fail(p, "a setting name has 1 to 47 characters of a-z, 0-9 and _", name);
	}

	if (strlen(value) >= RR_EXT_VALUE_MAX) {
		return fail(p, "value is too long", name);
	}

	for (uint32_t i = 0; i < sec->count; i++) {
		if (strcmp(sec->items[i].key, name) == 0) {
			return fail(p, "repeated setting", name);
		}
	}

	if (sec->count == RR_EXT_ITEMS_MAX) {
		return fail(p, "too many settings in one extension section", name);
	}

	rr_ext_item_config_t *it = &sec->items[sec->count++];

	snprintf(it->key, sizeof(it->key), "%s", name);
	snprintf(it->value, sizeof(it->value), "%s", value);
	it->line = p->line;
	return RR_OK;
}

static rr_status_t apply_setting(parser_t *p, const char *name, const char *value)
{
	if (p->section[0] == '\0') {
		return fail(p, "setting outside a section", name);
	}

	if (p->ext != NULL) {
		return apply_ext_item(p, name, value);
	}

	const rr_config_key_t *key = rr_config_find_key(p->section, name);

	if (key == NULL && strcmp(p->section, "cluster") == 0 &&
	    (strcmp(name, "peer") == 0 || strcmp(name, "peers") == 0 ||
	     strcmp(name, "bootstrap") == 0)) {
		return fail(p, "peer and bootstrap are removed: use rr_cluster start-cluster and add-node",
		            name);
	}

	if (key == NULL && strcmp(p->section, "cluster") == 0 &&
	    (strcmp(name, "max_frame_bytes") == 0 || strcmp(name, "max_inflight_appends") == 0)) {
		return fail(p,
		            "max_frame_bytes and max_inflight_appends are cluster-wide settings, not in "
		            "rr.conf: set them with rr_cluster start-cluster",
		            name);
	}

	if (key == NULL && strcmp(p->section, "cluster") == 0 && strcmp(name, "node_id") == 0) {
		return fail(p, "node_id is removed: the id comes from the address in the certificate", "");
	}

	if (key == NULL && strcmp(p->section, "cluster") == 0 && strcmp(name, "peer_id_prefix") == 0) {
		return fail(p, "peer_id_prefix is removed: a node certificate names the node address", "");
	}

	if (key == NULL) {
		return fail(p, "unknown setting", name);
	}

	if (key->kind == RR_CFG_STR && strlen(value) >= key->cap) {
		char what[RR_NAME_MAX + 64];

		snprintf(what, sizeof(what), "%s (length = %zu, at most %zu bytes)", name, strlen(value),
		         key->cap - 1u);
		return fail(p, "value is too long", what);
	}

	char why[RR_NAME_MAX + 64];

	if (rr_config_set_value(key, p->cfg, value, why, sizeof(why)) != RR_OK) {
		char what[RR_NAME_MAX + 64 + sizeof(why)];

		if (why[0] != '\0') {
			snprintf(what, sizeof(what), "%s (%s)", name, why);
		} else {
			snprintf(what, sizeof(what), "%s = %s", name, value);
		}

		return fail(p, "invalid value for", what);
	}

	if (key->target == RR_CFG_TARGET_TOPIC_DEFAULTS) {
		p->partitions_set = p->partitions_set || strcmp(name, "partitions") == 0;
		p->encryption_set = p->encryption_set || strcmp(name, "encryption") == 0;
	}

	return RR_OK;
}

static rr_status_t parse_line(parser_t *p, char *raw)
{
	if (strlen(raw) > LINE_MAX_BYTES) {
		char what[64];

		snprintf(what, sizeof(what), "at most %u bytes", (unsigned) LINE_MAX_BYTES);
		return fail(p, "line is too long", what);
	}

	char *line = trim(raw);

	if (line[0] == '\0' || line[0] == '#' || line[0] == ';') {
		return RR_OK;
	}

	if (line[0] == '[') {
		size_t len = strlen(line);

		if (line[len - 1] != ']') {
			return fail(p, "section header has no closing bracket", "");
		}

		line[len - 1] = '\0';

		char *name = trim(line + 1);

		p->ext = NULL;

		if (strncmp(name, EXT_PREFIX, EXT_PREFIX_LEN) == 0) {
			rr_status_t st = open_ext_section(p, name + EXT_PREFIX_LEN);

			if (st == RR_OK) {
				snprintf(p->section, sizeof(p->section), "%s", name);
			}

			return st;
		}

		if (!rr_config_is_section(name)) {
			return fail(p, "unknown section", name);
		}

		snprintf(p->section, sizeof(p->section), "%s", name);
		return RR_OK;
	}

	char *eq = strchr(line, '=');

	if (eq == NULL) {
		return fail(p, "expected name = value", "");
	}

	*eq = '\0';

	char *name = trim(line);

	if (name[0] == '\0') {
		return fail(p, "setting has no name", "");
	}

	return apply_setting(p, name, trim(eq + 1));
}

/* With only_ext, a line outside [ext.<only_ext>] is not read, so it cannot fail. */
static rr_status_t parse_line_only(parser_t *p, char *raw)
{
	char *line = trim(raw);

	if (line[0] == '[') {
		size_t len = strlen(line);

		p->ext = NULL;
		p->skip = true;

		if (line[len - 1] != ']') {
			return RR_OK;
		}

		line[len - 1] = '\0';

		char *name = trim(line + 1);

		if (strncmp(name, EXT_PREFIX, EXT_PREFIX_LEN) != 0 ||
		    strcmp(name + EXT_PREFIX_LEN, p->only_ext) != 0) {
			return RR_OK;
		}

		rr_status_t st = open_ext_section(p, name + EXT_PREFIX_LEN);

		if (st == RR_OK) {
			snprintf(p->section, sizeof(p->section), "%s", name);
			p->skip = false;
		}

		return st;
	}

	return p->skip ? RR_OK : parse_line(p, line);
}

static rr_status_t parse_text(rr_config_t *cfg, char *text, const char *only_ext, char *err,
                              size_t err_len)
{
	parser_t p;

	memset(&p, 0, sizeof(p));
	p.cfg = cfg;
	p.err = err;
	p.err_len = err_len;
	p.only_ext = only_ext;
	p.skip = only_ext != NULL;

	char *line = text;

	while (*line != '\0') {
		char *nl = strchr(line, '\n');

		if (nl != NULL) {
			*nl = '\0';
		}

		p.line++;

		rr_status_t st = only_ext != NULL ? parse_line_only(&p, line) : parse_line(&p, line);

		if (st != RR_OK) {
			return st;
		}

		if (nl == NULL) {
			break;
		}

		line = nl + 1;
	}

	if (!p.partitions_set) {
		cfg->topic_defaults.partitions = cfg->global.writer_threads;
	}

	if (!p.encryption_set) {
		cfg->topic_defaults.encryption_enabled = cfg->global.encryption_enabled;
	}

	return RR_OK;
}

rr_status_t rr_config_parse_text(rr_config_t *cfg, char *text, char *err, size_t err_len)
{
	return parse_text(cfg, text, NULL, err, err_len);
}

rr_status_t rr_config_parse_ext_text(rr_config_t *cfg, char *text, const char *name, char *err,
                                     size_t err_len)
{
	return parse_text(cfg, text, name, err, err_len);
}
