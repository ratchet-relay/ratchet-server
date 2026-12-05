#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/format/acl.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/server/server.h"
#include "server_client_internal.h"
#include "server_state_internal.h"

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

	uint8_t probe[RR_ACL_PAYLOAD_MAX_BYTES];
	size_t size = 0;
	rr_acl_change_t copy = *c;

	st = rr_acl_payload_encode(&copy, probe, &size);

	if (st == RR_OK) {
		st = rr_consensus_propose(srv->cluster.consensus, RR_TXLOG_ACL, size, fill_payload, &copy,
		                          index);
	}

	if (st == RR_OK) {
		srv->acl_change_index = *index;
	}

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

uint16_t rr_srvcl_topic_access(struct rr_server *srv, const char *principal, const char *topic,
                               uint8_t action, uint32_t *topic_id, rr_server_group_t **group)
{
	const rr_apply_t *cl = srv->cluster.replay.apply;
	rr_server_group_t *g = NULL;
	uint32_t group_id = 0;
	uint32_t id = 0;
	bool same = false;

	*topic_id = 0;
	*group = &srv->data;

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

	if (allowed && g != NULL) {
		*group = g;
	}

	if (!same) {
		return RR_NET_ERR_BUSY;
	}

	*topic_id = id;
	return allowed ? 0 : RR_NET_ERR_DENIED;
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
