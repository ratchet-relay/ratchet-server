#include "ratchet/core/log.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/storage/metafile.h"
#include "server_client_internal.h"
#include "server_state_internal.h"

rr_status_t rr_server_settings_load(struct rr_server *srv)
{
	const rr_meta_t *m = &srv->replay.meta;
	rr_net_settings_t s;

	rr_net_settings_default(&s);

	for (size_t i = 0; i < m->setting_count; i++) {
		if (rr_net_settings_set(&s, m->settings[i].key, m->settings[i].value) != RR_OK) {
			RR_LOG_ERROR("the saved cluster settings are not valid (key %u, value %llu)",
			             (unsigned) m->settings[i].key, (unsigned long long) m->settings[i].value);
			return RR_ERR_CORRUPT;
		}
	}

	rr_global_config_t *g = &srv->cfg.global;

	g->max_frame_bytes = s.max_frame_bytes;
	g->max_inflight_appends = (uint32_t) s.max_inflight_appends;
	g->min_voters = (uint32_t) s.min_voters;
	return RR_OK;
}

void rr_server_settings_get(const struct rr_server *srv, rr_net_settings_t *out)
{
	const rr_global_config_t *g = &srv->cfg.global;

	out->max_frame_bytes = g->max_frame_bytes;
	out->max_inflight_appends = g->max_inflight_appends;
	out->min_voters = g->min_voters;
}

rr_status_t rr_server_settings_store(struct rr_server *srv, const rr_net_settings_t *s)
{
	rr_meta_t *m = &srv->replay.meta;

	m->setting_count = 0;

	for (size_t i = 0; i < RR_NET_SETTINGS_COUNT; i++) {
		if (rr_net_settings_entry(s, i, &m->settings[i].key, &m->settings[i].value) != RR_OK) {
			return RR_ERR_INVALID;
		}

		m->setting_count++;
	}

	return RR_OK;
}
