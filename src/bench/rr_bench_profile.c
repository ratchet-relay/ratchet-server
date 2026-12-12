/* SPDX-License-Identifier: AGPL-3.0-only */

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/platform/file.h"
#include "rr_bench.h"

#define BUDGETS "budgets"

static const char *const commands[] = {"make_fixture", "commit", "apply", "replicate", "compare"};

typedef struct reader {
	bench_profile_t *p;
	const char *command;
	bool budgets_allowed;
	bool seen_command;
	bool seen_budgets;
	int section; /* 0 none, 1 the command, 2 [budgets] */
	unsigned line;
} reader_t;

static rr_status_t fail(const reader_t *r, const char *rule, const char *detail)
{
	fprintf(stderr, "rr_bench: %s in %s line %u (%s)\n", rule, r->p->path, r->line, detail);
	return RR_ERR_INVALID;
}

static char *trim(char *s)
{
	while (*s == ' ' || *s == '\t') {
		s++;
	}

	size_t len = strlen(s);

	while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r')) {
		s[--len] = '\0';
	}

	return s;
}

static bool known_command(const char *name)
{
	for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
		if (strcmp(name, commands[i]) == 0) {
			return true;
		}
	}

	return false;
}

static rr_status_t take_section(reader_t *r, char *line)
{
	size_t len = strlen(line);

	if (line[len - 1] != ']') {
		return fail(r, "bad section line", line);
	}

	line[len - 1] = '\0';

	const char *name = line + 1;

	if (strcmp(name, r->command) == 0) {
		if (r->seen_command) {
			return fail(r, "repeated section", name);
		}

		r->seen_command = true;
		r->section = 1;
		return RR_OK;
	}

	if (strcmp(name, BUDGETS) == 0) {
		if (!r->budgets_allowed) {
			return fail(r, "section not allowed for this command", name);
		}

		if (r->seen_budgets) {
			return fail(r, "repeated section", name);
		}

		r->seen_budgets = true;
		r->section = 2;
		return RR_OK;
	}

	return fail(r, known_command(name) ? "section of another command" : "unknown section", name);
}

static bool good_key(const char *key)
{
	if (*key == '\0') {
		return false;
	}

	for (; *key != '\0'; key++) {
		if (!((*key >= 'a' && *key <= 'z') || (*key >= '0' && *key <= '9') || *key == '_')) {
			return false;
		}
	}

	return true;
}

static rr_status_t take_key(reader_t *r, char *line)
{
	bench_profile_t *p = r->p;
	char *eq = strstr(line, " = ");
	size_t len = strlen(line);

	if (eq == NULL && len >= 2 && strcmp(line + len - 2, " =") == 0) {
		return fail(r, "empty value", line);
	}

	if (eq == NULL) {
		return fail(r, "line without \" = \"", line);
	}

	*eq = '\0';

	const char *key = line;
	const char *value = eq + 3;
	bool budget = r->section == 2;

	if (!good_key(key)) {
		return fail(r, "bad key", key);
	}

	for (size_t i = 0; i < p->count; i++) {
		if (p->entries[i].budget == budget && strcmp(p->entries[i].key, key) == 0) {
			return fail(r, "repeated key", key);
		}
	}

	if (p->count == BENCH_PROFILE_KEYS_MAX) {
		return fail(r, "more than 32 keys", key);
	}

	bench_profile_entry_t *e = &p->entries[p->count];
	int n = snprintf(e->text, sizeof(e->text), "--%s%s=%s", budget ? "budget=" : "", key, value);

	if (n < 0 || (size_t) n >= sizeof(e->text)) {
		return fail(r, "line too long", key);
	}

	size_t key_at = budget ? 9u : 2u;

	for (size_t i = key_at; i < key_at + strlen(key); i++) {
		if (e->text[i] == '_') {
			e->text[i] = '-';
		}
	}

	e->key = key;
	e->value = value;
	e->line = r->line;
	e->budget = budget;
	e->name_len = budget ? 6u : strlen(key);
	e->arg = e->text + 2u + e->name_len + 1u;
	p->count++;
	return RR_OK;
}

static rr_status_t take_line(reader_t *r, char *raw)
{
	size_t raw_len = strlen(raw);

	if (raw_len > BENCH_PROFILE_LINE_MAX) {
		char detail[64];

		snprintf(detail, sizeof(detail), "length %zu, limit %u", raw_len, BENCH_PROFILE_LINE_MAX);
		return fail(r, "line too long", detail);
	}

	char *line = trim(raw);

	if (line[0] == '\0' || line[0] == '#' || line[0] == ';') {
		return RR_OK;
	}

	if (line[0] == '[') {
		return take_section(r, line);
	}

	if (r->section == 0) {
		return fail(r, "key before a section", line);
	}

	return take_key(r, line);
}

static rr_status_t read_text(bench_profile_t *p, size_t *len)
{
	rr_file_t file = {.fd = -1};
	uint64_t size = 0;
	rr_status_t st = rr_file_open(p->path, RR_FILE_READ, &file);

	if (st == RR_OK) {
		st = rr_file_size(&file, &size);
	}

	if (st == RR_OK && size > BENCH_PROFILE_MAX) {
		fprintf(stderr, "rr_bench: profile too large: %s (size %" PRIu64 " bytes, limit %u)\n",
		        p->path, size, BENCH_PROFILE_MAX);
		st = RR_ERR_LIMIT;
	}

	if (st == RR_OK) {
		st = rr_file_pread(&file, p->text, (size_t) size, 0, len);
	}

	rr_file_close(&file);

	if (st != RR_OK && st != RR_ERR_LIMIT) {
		fprintf(stderr, "rr_bench: cannot read the profile %s, status %d\n", p->path, (int) st);
	}

	return st;
}

rr_status_t bench_profile_load(const char *path, const char *command, bool budgets,
                               bench_profile_t *p)
{
	size_t len = 0;

	p->path = path;
	p->count = 0;

	rr_status_t st = read_text(p, &len);

	if (st != RR_OK) {
		return st;
	}

	p->text[len] = '\0';

	if (memchr(p->text, '\0', len) != NULL) {
		fprintf(stderr, "rr_bench: profile holds a zero byte: %s\n", path);
		return RR_ERR_INVALID;
	}

	reader_t r = {.p = p, .command = command, .budgets_allowed = budgets};

	for (char *line = p->text; st == RR_OK && line != NULL;) {
		char *next = strchr(line, '\n');

		if (next != NULL) {
			*next++ = '\0';
		}

		r.line++;
		st = take_line(&r, line);
		line = next;
	}

	if (st == RR_OK && !r.seen_command) {
		fprintf(stderr, "rr_bench: no [%s] section in %s\n", command, path);
		st = RR_ERR_INVALID;
	}

	return st;
}
