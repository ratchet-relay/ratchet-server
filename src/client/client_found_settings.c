/* SPDX-License-Identifier: Apache-2.0 */

#include "client_conn_internal.h"
#include "ratchet/core/mem.h"

rrc_status_t rrc_found_settings_new(rrc_found_settings_t **out)
{
	if (out == NULL) {
		return RRC_ERR_ARG;
	}

	*out = RR_NEW(RR_MEM_CLIENT, rrc_found_settings_t);

	if (*out == NULL) {
		return RRC_ERR_NOMEM;
	}

	rr_net_settings_default(&(*out)->values);
	return RRC_OK;
}

void rrc_found_settings_free(rrc_found_settings_t *settings)
{
	rr_free(settings);
}

/* The range of each key is the wire table, the one the server checks. */
static rrc_status_t set_key(rrc_found_settings_t *settings, uint16_t key, uint64_t value)
{
	if (settings == NULL || rr_net_settings_set(&settings->values, key, value) != RR_OK) {
		return RRC_ERR_ARG;
	}

	return RRC_OK;
}

rrc_status_t rrc_found_settings_set_max_frame_bytes(rrc_found_settings_t *settings, uint64_t bytes)
{
	return set_key(settings, RRC_SETTING_MAX_FRAME_BYTES, bytes);
}

rrc_status_t rrc_found_settings_set_max_inflight_appends(rrc_found_settings_t *settings,
                                                         uint64_t appends)
{
	return set_key(settings, RRC_SETTING_MAX_INFLIGHT_APPENDS, appends);
}

rrc_status_t rrc_found_settings_set_min_voters(rrc_found_settings_t *settings, uint64_t voters)
{
	return set_key(settings, RRC_SETTING_MIN_VOTERS, voters);
}

rrc_status_t rrc_found_settings_set_max_groups(rrc_found_settings_t *settings, uint64_t groups)
{
	return set_key(settings, RRC_SETTING_MAX_GROUPS, groups);
}
