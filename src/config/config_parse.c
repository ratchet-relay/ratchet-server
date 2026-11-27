#include <stdio.h>
#include <string.h>

#include "config_parse_internal.h"

#define LINE_MAX_BYTES 1024u
#define SECTION_MAX_BYTES 24u

typedef struct parser {
	rr_config_t *cfg;
	char section[SECTION_MAX_BYTES];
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

static rr_status_t apply_setting(parser_t *p, const char *name, const char *value)
{
	if (p->section[0] == '\0') {
		return fail(p, "setting outside a section", name);
	}

	const rr_config_key_t *key = rr_config_find_key(p->section, name);

	if (key == NULL) {
		return fail(p, "unknown setting", name);
	}

	if (rr_config_set_value(key, p->cfg, value) != RR_OK) {
		char what[RR_NAME_MAX + 64];

		snprintf(what, sizeof(what), "%s = %s", name, value);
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
		return fail(p, "line is too long", "");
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

rr_status_t rr_config_parse_text(rr_config_t *cfg, char *text, char *err, size_t err_len)
{
	parser_t p;

	memset(&p, 0, sizeof(p));
	p.cfg = cfg;
	p.err = err;
	p.err_len = err_len;

	char *line = text;

	while (*line != '\0') {
		char *nl = strchr(line, '\n');

		if (nl != NULL) {
			*nl = '\0';
		}

		p.line++;

		rr_status_t st = parse_line(&p, line);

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
