#ifndef RR_TXN_ACL_H
#define RR_TXN_ACL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/status.h"
#include "format/acl.h"

/*
 * The ACL table of one group: an ordered list of allow rules and a version. Every change that
 * succeeds adds 1 to the version. The apply step owns the table and the Raft thread reads it.
 * Not thread safe.
 */
typedef struct rr_acl_table rr_acl_table_t;

rr_status_t rr_acl_table_create(rr_acl_table_t **out);
void rr_acl_table_destroy(rr_acl_table_t *t);

/* Replace the table with a saved one. RR_ERR_CORRUPT for a bad or repeated rule. */
rr_status_t rr_acl_table_load(rr_acl_table_t *t, uint64_t version, const rr_acl_rule_t *rules,
                              size_t count);

uint64_t rr_acl_table_version(const rr_acl_table_t *t);
size_t rr_acl_table_count(const rr_acl_table_t *t);

/* NULL when i is out of range. The pointer is valid until the next change. */
const rr_acl_rule_t *rr_acl_table_rule(const rr_acl_table_t *t, size_t i);

/* The rules in order, or NULL for an empty table. For the checkpoint. */
const rr_acl_rule_t *rr_acl_table_rules(const rr_acl_table_t *t);

/*
 * Apply a change. ADD adds the actions to the rule with the same principal and topic pattern and
 * makes the rule when it is new. REMOVE takes the actions away and deletes a rule that has none
 * left. RR_ERR_CONFLICT when expected_version is not the version of the table, RR_ERR_NOT_FOUND
 * for a REMOVE of a rule that does not exist, RR_ERR_LIMIT when an ADD would pass RR_ACL_RULES_MAX,
 * RR_ERR_INVALID for a bad change. The table is not touched on an error.
 */
rr_status_t rr_acl_table_change(rr_acl_table_t *t, const rr_acl_change_t *c);

/* The status rr_acl_table_change would return, without changing the table. */
rr_status_t rr_acl_table_check(const rr_acl_table_t *t, const rr_acl_change_t *c);

/* True when a rule matches the principal and the topic and has the action. Deny by default. */
bool rr_acl_table_allows(const rr_acl_table_t *t, const char *principal, const char *topic,
                         uint8_t action);

/* True when any rule has the admin action on the topic pattern "*". */
bool rr_acl_table_has_full_admin(const rr_acl_table_t *t);

#endif
