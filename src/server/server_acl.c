/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/acl.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/server/server.h"
#include "server_client_internal.h"
#include "server_state_internal.h"

/* Two ACL batches at the limit, about 300 KB: too large for a thread stack. */
typedef struct acl_scratch {
	rr_acl_change_t copy;
	uint8_t probe[RR_ACL_PAYLOAD_MAX_BYTES];
} acl_scratch_t;

static const rr_acl_table_t *table(const struct rr_server *srv)
{
	return rr_apply_acl(srv->cluster.replay.apply);
}

static rr_status_t fill_payload(void *ctx, uint8_t *out, size_t len)
{
	size_t written = 0;
	rr_status_t st = rr_acl_payload_encode(ctx, out, &written);

	return st == RR_OK && written != len ? RR_ERR_INVALID : st;
}

rr_status_t rr_srvacl_admin_scope(const rr_acl_table_t *t, const char *principal,
                                  const char ***scope, size_t *count)
{
	size_t n = 0;

	*scope = NULL;
	*count = 0;

	for (size_t i = 0; i < rr_acl_table_count(t); i++) {
		const rr_acl_rule_t *r = rr_acl_table_rule(t, i);

		n += (r->actions & RR_ACL_ADMIN) != 0 && rr_acl_pattern_match(r->principal, principal) ? 1u
		                                                                                       : 0u;
	}

	if (n == 0) {
		return RR_OK;
	}

	*scope = rr_alloc(RR_MEM_MISC, n * sizeof(**scope));

	if (*scope == NULL) {
		return RR_ERR_NOMEM;
	}

	for (size_t i = 0; i < rr_acl_table_count(t); i++) {
		const rr_acl_rule_t *r = rr_acl_table_rule(t, i);

		if ((r->actions & RR_ACL_ADMIN) != 0 && rr_acl_pattern_match(r->principal, principal)) {
			(*scope)[(*count)++] = r->topic;
		}
	}

	return RR_OK;
}

bool rr_srvacl_in_scope(const char *const *scope, size_t count, const char *topic)
{
	for (size_t i = 0; i < count; i++) {
		if (rr_acl_pattern_covers(scope[i], topic)) {
			return true;
		}
	}

	return false;
}

/* Every table rule of exactly this principal is in the scope. */
static bool principal_in_scope(const rr_acl_table_t *t, const char *const *scope, size_t count,
                               const char *principal)
{
	for (size_t i = 0; i < rr_acl_table_count(t); i++) {
		const rr_acl_rule_t *r = rr_acl_table_rule(t, i);

		if (strcmp(r->principal, principal) == 0 && !rr_srvacl_in_scope(scope, count, r->topic)) {
			return false;
		}
	}

	return true;
}

static bool row_in_scope(const rr_acl_table_t *t, const char *const *scope, size_t count,
                         const rr_acl_row_t *row)
{
	if (row->op == RR_ACL_OP_REMOVE_PRINCIPAL) {
		return principal_in_scope(t, scope, count, row->rule.principal);
	}

	return rr_srvacl_in_scope(scope, count, row->rule.topic);
}

rr_status_t rr_srvacl_change_in_scope(const struct rr_server *srv, const char *principal,
                                      const rr_acl_change_t *c, uint32_t *row)
{
	const rr_acl_table_t *t = table(srv);
	const char **scope = NULL;
	size_t count = 0;
	rr_status_t st = rr_srvacl_admin_scope(t, principal, &scope, &count);

	for (uint32_t i = 0; st == RR_OK && i < c->count; i++) {
		const rr_acl_row_t *r = &c->rows[i];

		*row = i;

		if (!row_in_scope(t, scope, count, r)) {
			st = RR_ERR_DENIED;
		} else if (r->op == RR_ACL_OP_ADD && (r->rule.actions & RR_ACL_MONITOR) != 0) {
			st = RR_ERR_INVALID;
		}
	}

	rr_free(scope);
	return st;
}

/* A row of the change takes admin away from the rule. */
static bool removes_admin(const rr_acl_change_t *c, const rr_acl_rule_t *rule)
{
	for (uint32_t i = 0; i < c->count; i++) {
		const rr_acl_row_t *r = &c->rows[i];
		bool same = strcmp(r->rule.principal, rule->principal) == 0;

		if ((r->op == RR_ACL_OP_REMOVE_PRINCIPAL && same) ||
		    (r->op == RR_ACL_OP_REMOVE && same && (r->rule.actions & RR_ACL_ADMIN) != 0 &&
		     strcmp(r->rule.topic, rule->topic) == 0)) {
			return true;
		}
	}

	return false;
}

bool rr_srvacl_drops_own_admin(const struct rr_server *srv, const char *principal,
                               const rr_acl_change_t *c)
{
	const rr_acl_table_t *t = table(srv);
	bool had = false;

	for (size_t i = 0; i < rr_acl_table_count(t); i++) {
		const rr_acl_rule_t *r = rr_acl_table_rule(t, i);

		if ((r->actions & RR_ACL_ADMIN) == 0 || !rr_acl_pattern_match(r->principal, principal)) {
			continue;
		}

		if (!removes_admin(c, r)) {
			return false;
		}

		had = true;
	}

	for (uint32_t i = 0; had && i < c->count; i++) {
		const rr_acl_row_t *r = &c->rows[i];

		if (r->op == RR_ACL_OP_ADD && (r->rule.actions & RR_ACL_ADMIN) != 0 &&
		    rr_acl_pattern_match(r->rule.principal, principal)) {
			return false;
		}
	}

	return had;
}

rr_status_t rr_server_acl_change(rr_server_t *srv, const rr_acl_change_t *c, uint64_t *index)
{
	if (!rr_consensus_is_leader(srv->cluster.consensus)) {
		return RR_ERR_DENIED;
	}

	if (!rr_srvtopic_table_ready(srv) ||
	    srv->acl_change_index > rr_consensus_applied_index(srv->cluster.consensus)) {
		return RR_ERR_TIMEOUT;
	}

	bool changed = false;
	rr_status_t st = rr_acl_table_check(table(srv), c, &changed);

	if (st != RR_OK) {
		return st;
	}

	if (!changed) {
		*index = 0;
		return RR_OK;
	}

	if (rr_server_queue_room(srv) == 0) {
		return RR_ERR_NOMEM;
	}

	acl_scratch_t *w = RR_NEW(RR_MEM_TXN, acl_scratch_t);

	if (w == NULL) {
		return RR_ERR_NOMEM;
	}

	size_t size = 0;

	w->copy = *c;
	st = rr_acl_payload_encode(&w->copy, w->probe, &size);

	if (st == RR_OK) {
		st = rr_srvfull_propose(&srv->cluster, RR_TXLOG_ACL, size, fill_payload, &w->copy, index);
	}

	if (st == RR_OK) {
		srv->acl_change_index = *index;
	}

	rr_free(w);
	return st;
}

uint64_t rr_server_acl_version(const rr_server_t *srv)
{
	return rr_acl_table_version(table(srv));
}

int rr_server_authorize(const rr_server_t *srv, const char *principal, const char *topic,
                        uint8_t action)
{
	const rr_acl_table_t *t = table(srv);

	if (rr_acl_table_allows(t, principal, topic, action)) {
		return 1;
	}

	const char *admin = srv->cfg.global.admin_principal;

	/* Deny by default: an empty admin_principal matches nobody. */
	if (action == RR_ACL_ADMIN && admin[0] != '\0' && strcmp(admin, principal) == 0 &&
	    !rr_acl_table_has_full_admin(t)) {
		RR_LOG_WARN("the bootstrap admin principal is in use: no ACL rule gives full admin");
		return 1;
	}

	return 0;
}

uint16_t rr_srvcl_topic_route(struct rr_server *srv, const char *principal, const char *topic,
                              uint8_t action, uint32_t *topic_id, rr_server_group_t **group,
                              uint32_t *elsewhere)
{
	const rr_apply_t *cl = srv->cluster.replay.apply;
	rr_server_group_t *g = NULL;
	uint32_t group_id = 0;
	uint32_t id = 0;
	uint64_t changed = 0;
	bool same = false;

	*topic_id = 0;
	*group = NULL;
	*elsewhere = 0;

	if (rr_apply_find_topic_name(cl, topic, &id) == RR_OK) {
		g = rr_apply_topic_group(cl, id, &group_id) == RR_OK
		        ? rr_server_group_find_data(srv, group_id)
		        : NULL;
		same = g != NULL && rr_apply_has_topic(g->replay.apply, id);
	} else {
		same = rr_srvtopic_group_named(srv, topic, &id) == NULL;
		id = 0;
	}

	bool allowed = rr_server_authorize(srv, principal, topic, action) != 0;
	uint32_t away = 0;

	if (!same && g == NULL && rr_srvmember_place(srv, group_id, &changed) != NULL) {
		away = group_id;
	} else {
		*group = allowed && g != NULL ? g : rr_server_group_find_data(srv, RR_GROUP_DEFAULT_ID);
		away = *group == NULL ? RR_GROUP_DEFAULT_ID : 0;
	}

	if (away != 0) {
		*group = NULL;

		if (!allowed) {
			return RR_NET_ERR_DENIED;
		}

		*elsewhere = away;
		return RR_NET_ERR_BUSY;
	}

	if (!same) {
		return RR_NET_ERR_BUSY;
	}

	*topic_id = id;
	return allowed ? 0 : RR_NET_ERR_DENIED;
}

uint16_t rr_srvcl_topic_access(struct rr_server *srv, const char *principal, const char *topic,
                               uint8_t action, uint32_t *topic_id, rr_server_group_t **group)
{
	uint32_t elsewhere = 0;

	return rr_srvcl_topic_route(srv, principal, topic, action, topic_id, group, &elsewhere);
}

int rr_server_topic_visible(const rr_server_t *srv, const char *principal, const char *topic)
{
	const rr_acl_table_t *t = table(srv);
	const char *admin = srv->cfg.global.admin_principal;

	if (rr_acl_table_allows(t, principal, topic, RR_ACL_PUBLISH) ||
	    rr_acl_table_allows(t, principal, topic, RR_ACL_CONSUME) ||
	    rr_acl_table_allows(t, principal, topic, RR_ACL_ADMIN)) {
		return 1;
	}

	return admin[0] != '\0' && strcmp(admin, principal) == 0 && !rr_acl_table_has_full_admin(t);
}

void rr_server_acl_warn_bootstrap(const struct rr_server *srv)
{
	if (srv->cfg.global.admin_principal[0] != '\0' && !rr_acl_table_has_full_admin(table(srv))) {
		RR_LOG_WARN("the bootstrap admin principal is active: no ACL rule gives full admin "
		            "(admin_principal is set)");
	}
}

rr_status_t rr_server_acl_save(struct rr_server *srv)
{
	if (rr_server_acl_version(srv) == srv->cluster.replay.meta.acl_version) {
		return RR_OK;
	}

	return rr_server_cluster_checkpoint(srv);
}
