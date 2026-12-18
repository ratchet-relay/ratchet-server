/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_CLI_ACL_H
#define RR_CLI_ACL_H

#include <stdio.h>

#include "cli_common.h"

/* The subcommands of rr_acl. Each takes the argument list that starts at its own name. */
int acl_create(int argc, char **argv);
int acl_alter(int argc, char **argv);
int acl_drop(int argc, char **argv);

#define ACL_GRANTS_MAX RRC_ACL_BATCH_MAX

/* The tools include only the client header, so core/macros.h is out of reach. */
#define ACL_UNUSED(x) ((void) (x))

/* A topic pattern and the actions to add or take away, from "TOPIC:ACTIONS". */
typedef struct acl_grant {
	char topic[RRC_ACL_TOPIC_MAX + 1];
	uint8_t actions;
	uint8_t op; /* RRC_ACL_ADD or RRC_ACL_REMOVE */
} acl_grant_t;

/*
 * Parse "TOPIC:ACTIONS". ACTIONS is a comma separated list of publish, consume, admin, monitor, or
 * all (all has no monitor). Returns 0 on success, -1 on a bad value.
 */
int acl_parse_grant(const char *spec, uint8_t op, acl_grant_t *out);

/* 1 when pattern is 1 to max printable bytes with no space and "*" only last. */
int acl_pattern_ok(const char *pattern, size_t max);

/* "publish,consume" for a set of action bits. out has at least 32 bytes. */
const char *acl_actions_text(uint8_t actions, char *out);

void acl_print_rules(FILE *to, const rrc_acl_rule_t *rules, size_t count);

/* Print the rules whose principal pattern equals principal, or "(no rules)". */
void acl_print_principal(FILE *to, const rrc_acl_rule_t *rules, size_t count,
                         const char *principal);

/* True when the rule gives admin on the topic pattern "*". */
int acl_full_admin(const rrc_acl_rule_t *rule);

/* A row of a planned change; acl_apply turns the rows into a library batch. */
typedef struct acl_row {
	uint8_t op; /* RRC_ACL_ADD, RRC_ACL_REMOVE or RRC_ACL_REMOVE_PRINCIPAL */
	rrc_acl_rule_t rule;
} acl_row_t;

/* What the server did with a change, kept past the next request on the connection. */
typedef struct acl_done {
	uint64_t version;
	uint64_t log_index;
} acl_done_t;

/* The rows of a change that adds or takes away the grants of one principal, in order. */
typedef struct acl_grant_plan {
	const char *principal;
	const acl_grant_t *grants;
	size_t count;
} acl_grant_plan_t;

/*
 * Fill the rows of a change from the rules that the server holds now. Returns 0 to send the rows
 * (*rows_n is set), or a CLI_EXIT_* code to stop: the function has printed its own message.
 */
typedef int (*acl_plan_fn)(void *ctx, const rrc_acl_rule_t *rules, size_t count, acl_row_t *rows,
                           size_t *rows_n);

/* An acl_plan_fn for an acl_grant_plan_t. */
int acl_plan_grants(void *ctx, const rrc_acl_rule_t *rules, size_t count, acl_row_t *rows,
                    size_t *rows_n);

/*
 * Read the rules (filter NULL reads all of them), plan the change on them, send it with the version
 * that was read, and read again when the table changed in between. On CLI_EXIT_OK, *out says what
 * the server did, and *before holds the rules that were read for the plan (the caller frees it with
 * rrc_acl_free). Prints the reason to stderr on failure. *c may change: see CLI_RETRY.
 */
int acl_apply(const char *prog, rrc_conn_t **c, const char *filter, acl_plan_fn plan, void *ctx,
              acl_done_t *out, rrc_acl_rule_t **before, size_t *before_n);

#endif
