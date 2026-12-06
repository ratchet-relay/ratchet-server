/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_TXN_ACL_H
#define RR_TXN_ACL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/format/acl.h"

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
 * Apply a batch. The rows run in order on a copy of the table, so a row sees the rows before it.
 * ADD adds actions to the rule with the same principal and topic pattern and makes the rule when
 * it is new. REMOVE takes actions away and deletes a rule with none left. REMOVE_PRINCIPAL deletes
 * every rule with exactly that principal pattern. When every row succeeds and the result differs,
 * the copy replaces the table and the version grows by 1, once. A batch with no net change is
 * RR_OK and leaves the version. Errors, with the table untouched: RR_ERR_INVALID for a bad batch,
 * RR_ERR_CONFLICT when expected_version is not the table version (checked after INVALID),
 * RR_ERR_NOT_FOUND for a REMOVE or REMOVE_PRINCIPAL that finds nothing, RR_ERR_LIMIT when the rules
 * would pass RR_ACL_RULES_MAX, RR_ERR_NOMEM.
 */
rr_status_t rr_acl_table_change(rr_acl_table_t *t, const rr_acl_change_t *c);

/* How many rules have a topic pattern that is exactly the topic name. */
size_t rr_acl_table_count_topic(const rr_acl_table_t *t, const char *topic);

/*
 * Remove every rule whose topic pattern is exactly the topic name, for any principal. A rule with a
 * prefix pattern stays. The version grows by 1 when a rule went. Returns how many rules went.
 */
size_t rr_acl_table_drop_topic(rr_acl_table_t *t, const char *topic);

/*
 * The status rr_acl_table_change would return, without changing the table. On RR_OK, *changed
 * (when not NULL) tells whether the table would change.
 */
rr_status_t rr_acl_table_check(const rr_acl_table_t *t, const rr_acl_change_t *c, bool *changed);

/* True when a rule matches the principal and the topic and has the action. Deny by default. */
bool rr_acl_table_allows(const rr_acl_table_t *t, const char *principal, const char *topic,
                         uint8_t action);

/* True when any rule has the admin action on the topic pattern "*". */
bool rr_acl_table_has_full_admin(const rr_acl_table_t *t);

#endif
