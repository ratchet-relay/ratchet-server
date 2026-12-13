/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/server/server.h"
#include "ratchet/txn/apply.h"
#include "server_extload_internal.h"
#include "server_state_internal.h"

void rr_extload_build(rr_extload_t *x, const rr_config_t *cfg, const rr_ext_seal_t *seal)
{
	for (uint32_t i = 0; i < cfg->ext_section_count; i++) {
		const rr_ext_section_config_t *c = &cfg->ext_sections[i];

		for (uint32_t j = 0; j < c->count; j++) {
			x->items[i][j].key = c->items[j].key;
			x->items[i][j].value = c->items[j].value;
			x->items[i][j].line = c->items[j].line;
		}

		x->sections[i].name = c->name;
		x->sections[i].line = c->line;
		x->sections[i].items = x->items[i];
		x->sections[i].count = c->count;
	}

	x->settings.base_dir = cfg->global.datadir;
	x->settings.sections = x->sections;
	x->settings.section_count = cfg->ext_section_count;
	x->settings.memory_pool_bytes = cfg->global.extension_pool_bytes;
	x->settings.seal = seal;
}

static bool listed(const rr_global_config_t *g, const char *path)
{
	for (uint32_t i = 0; i < g->extension_count; i++) {
		if (strcmp(g->extensions[i].path, path) == 0) {
			return true;
		}
	}

	return false;
}

int rr_srvext_reload(struct rr_server *srv, const rr_config_t *cand)
{
	rr_global_config_t *run = &srv->cfg.global;
	rr_extload_t x;

	if (srv->ext == NULL) {
		RR_LOG_WARN("reload: this server has no extension manager, the extension list needs a "
		            "restart");

		return RR_SRVEXT_RESTART;
	}

	unsigned added = 0;
	unsigned failed = 0;
	unsigned kept = 0;

	rr_extload_build(&x, cand, srv->ext_seal);
	x.settings.memory_pool_bytes = run->extension_pool_bytes;

	for (size_t i = 0; i < rr_ext_count(*srv->ext); i++) {
		if (!listed(&cand->global, rr_ext_path(*srv->ext, i))) {
			RR_LOG_WARN("reload: the extension is no longer listed: needs a restart, it stays "
			            "loaded (extension = %s)",
			            rr_ext_path(*srv->ext, i));
			kept++;
		}
	}

	for (uint32_t i = 0; i < cand->global.extension_count; i++) {
		const char *path = cand->global.extensions[i].path;
		rr_ext_spec_t spec = {path};

		if (rr_ext_has_path(*srv->ext, path)) {
			continue;
		}

		rr_status_t st = rr_ext_add(srv->ext, &spec, &x.settings);

		if (st != RR_OK) {
			RR_LOG_ERROR("reload: cannot load the extension, status %d (extension = %s)", (int) st,
			             path);
			failed++;
			continue;
		}

		memcpy(&run->extensions[run->extension_count], &cand->global.extensions[i],
		       sizeof(run->extensions[0]));
		run->extension_count++;
		added++;
	}

	if (added > 0) {
		for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
			rr_srvext_apply_role(g);
			rr_apply_ext_restore(g->replay.apply);
			rr_apply_ext_check(g->replay.apply);
		}
	}

	if (failed > 0) {
		return RR_SRVEXT_FAILED;
	}

	return added == 0 && kept > 0 ? RR_SRVEXT_RESTART : RR_SRVEXT_APPLIED;
}

uint32_t rr_srvext_role(const rr_server_group_t *g)
{
	if (g == NULL || g->consensus == NULL) {
		return 0;
	}

	if (rr_consensus_is_leader(g->consensus)) {
		return RR_EXT_ROLE_LEADER;
	}

	return rr_consensus_is_voting(g->consensus) ? RR_EXT_ROLE_FOLLOWER : RR_EXT_ROLE_LEARNER;
}

void rr_srvext_apply_role(rr_server_group_t *g)
{
	if (rr_hooks_active()) {
		rr_apply_set_ext_role(g->replay.apply, g->id, rr_srvext_role(g));
	}
}

void rr_srvext_set_seal(struct rr_server *srv, const rr_ext_seal_t *seal)
{
	srv->ext_seal = seal;
}

void rr_server_set_extensions(rr_server_t *srv, rr_ext_manager_t **ext)
{
	srv->ext = ext;
}
