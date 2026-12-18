/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "rr_acl.h"

#define APPLY_ATTEMPTS 3

int acl_pattern_ok(const char *pattern, size_t max)
{
	size_t len = strlen(pattern);

	if (len == 0 || len > max) {
		return 0;
	}

	for (size_t i = 0; i < len; i++) {
		unsigned char ch = (unsigned char) pattern[i];

		if (ch <= ' ' || ch >= 0x7f || (ch == '*' && i + 1u != len)) {
			return 0;
		}
	}

	return 1;
}

static int parse_actions(const char *text, uint8_t *out)
{
	char copy[64];
	uint8_t bits = 0;

	if (strlen(text) >= sizeof(copy) || text[0] == '\0') {
		return -1;
	}

	memcpy(copy, text, strlen(text) + 1u);

	for (char *save = NULL, *tok = strtok_r(copy, ",", &save); tok != NULL;
	     tok = strtok_r(NULL, ",", &save)) {
		if (strcmp(tok, "publish") == 0) {
			bits |= RRC_ACL_PUBLISH;
		} else if (strcmp(tok, "consume") == 0) {
			bits |= RRC_ACL_CONSUME;
		} else if (strcmp(tok, "admin") == 0) {
			bits |= RRC_ACL_ADMIN;
		} else if (strcmp(tok, "monitor") == 0) {
			bits |= RRC_ACL_MONITOR;
		} else if (strcmp(tok, "all") == 0) {
			bits |= RRC_ACL_PUBLISH | RRC_ACL_CONSUME | RRC_ACL_ADMIN;
		} else {
			return -1;
		}
	}

	if (bits == 0) {
		return -1;
	}

	*out = bits;
	return 0;
}

int acl_parse_grant(const char *spec, uint8_t op, acl_grant_t *out)
{
	const char *colon = strrchr(spec, ':');

	if (colon == NULL || colon == spec || (size_t) (colon - spec) > RRC_ACL_TOPIC_MAX) {
		return -1;
	}

	memset(out, 0, sizeof(*out));
	memcpy(out->topic, spec, (size_t) (colon - spec));

	if (!acl_pattern_ok(out->topic, RRC_ACL_TOPIC_MAX) ||
	    parse_actions(colon + 1, &out->actions) != 0) {
		return -1;
	}

	out->op = op;
	return 0;
}

const char *acl_actions_text(uint8_t actions, char *out)
{
	out[0] = '\0';

	if ((actions & RRC_ACL_PUBLISH) != 0) {
		strcat(out, "publish");
	}

	if ((actions & RRC_ACL_CONSUME) != 0) {
		strcat(out, out[0] != '\0' ? ",consume" : "consume");
	}

	if ((actions & RRC_ACL_ADMIN) != 0) {
		strcat(out, out[0] != '\0' ? ",admin" : "admin");
	}

	if ((actions & RRC_ACL_MONITOR) != 0) {
		strcat(out, out[0] != '\0' ? ",monitor" : "monitor");
	}

	return out;
}

void acl_print_principal(FILE *to, const rrc_acl_list_t *rules, const char *principal)
{
	size_t shown = 0;

	for (size_t i = 0; i < rrc_acl_list_count(rules); i++) {
		const rrc_acl_rule_t *r = rrc_acl_list_at(rules, i);
		char text[32];

		if (strcmp(r->principal, principal) == 0) {
			fprintf(to, "  %s  %s  %s\n", r->principal, r->topic,
			        acl_actions_text(r->actions, text));
			shown++;
		}
	}

	if (shown == 0) {
		fputs("  (no rules)\n", to);
	}
}

int acl_full_admin(const rrc_acl_rule_t *rule)
{
	return (rule->actions & RRC_ACL_ADMIN) != 0 && strcmp(rule->topic, "*") == 0;
}

int acl_plan_grants(void *ctx, const rrc_acl_list_t *rules, acl_row_t *rows, size_t *rows_n)
{
	const acl_grant_plan_t *p = ctx;

	ACL_UNUSED(rules);

	for (size_t i = 0; i < p->count; i++) {
		rows[i].op = p->grants[i].op;
		rows[i].rule.actions = p->grants[i].actions;
		rows[i].rule.principal = p->principal;
		rows[i].rule.topic = p->grants[i].topic;
	}

	*rows_n = p->count;
	return 0;
}

/* The library batch of the planned rows. */
static rrc_status_t build_batch(const acl_row_t *rows, size_t rows_n, rrc_acl_batch_t **out)
{
	rrc_acl_batch_t *b = NULL;
	rrc_status_t st = rrc_acl_batch_new(&b);

	for (size_t i = 0; st == RRC_OK && i < rows_n; i++) {
		st = rrc_acl_batch_add(b, rows[i].op, rows[i].rule.principal, rows[i].rule.topic,
		                       rows[i].rule.actions);
	}

	if (st != RRC_OK) {
		rrc_acl_batch_free(b);
		b = NULL;
	}

	*out = b;
	return st;
}

int acl_apply(const char *prog, rrc_conn_t **c, const char *filter, acl_plan_fn plan, void *ctx,
              acl_done_t *out, rrc_acl_list_t **before)
{
	static acl_row_t rows[RRC_ACL_BATCH_MAX];

	for (int attempt = 0; attempt < APPLY_ATTEMPTS; attempt++) {
		rrc_acl_list_t *rules = NULL;
		size_t rows_n = 0;
		uint64_t version = 0;
		rrc_status_t st = RRC_OK;

		CLI_RETRY(st, *c, rrc_acl_list(*c, filter, &rules, &version));

		if (st != RRC_OK) {
			return cli_report(prog, *c, st);
		}

		int rc = plan(ctx, rules, rows, &rows_n);

		if (rc != 0) {
			rrc_acl_list_free(rules);
			return rc;
		}

		rrc_acl_batch_t *batch = NULL;
		const rrc_acl_changed_t *done = NULL;

		st = build_batch(rows, rows_n, &batch);

		if (st == RRC_OK) {
			CLI_RETRY(st, *c, rrc_acl_change(*c, version, batch, &done));
		}

		rrc_acl_batch_free(batch);

		if (st == RRC_OK) {
			out->version = done->version;
			out->log_index = done->log_index;
			*before = rules;
			return CLI_EXIT_OK;
		}

		rrc_acl_list_free(rules);

		if (st != RRC_ERR_SERVER || rrc_last_server_error(*c) != RRC_SRV_ACL_VERSION) {
			return cli_report(prog, *c, st);
		}
	}

	fprintf(stderr, "%s: the ACL rules keep changing: try again\n", prog);
	return CLI_EXIT_FAIL;
}
