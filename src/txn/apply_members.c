/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/format/config_payload.h"
#include "txn_apply_internal.h"

const rr_group_members_t *rr_apply_members(const rr_apply_t *a)
{
	return &a->members;
}

rr_status_t rr_apply_members_load(rr_apply_t *a, const rr_meta_t *m)
{
	memset(&a->members, 0, sizeof(a->members));

	if (m->applied_index != 0) {
		a->members = m->applied_members;
		return RR_OK;
	}

	for (size_t i = 0; i < m->member_count; i++) {
		if (rr_group_members_put(&a->members, m->members[i].id, m->members[i].voting != 0) !=
		    RR_OK) {
			return RR_ERR_CORRUPT;
		}
	}

	return RR_OK;
}

rr_status_t rr_apply_members_config_entry(rr_apply_t *a, const rr_txlog_entry_t *e)
{
	rr_config_change_t ch;

	if (rr_config_payload_decode(e->payload, e->payload_len, &ch) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	uint32_t id = (uint32_t) ch.node_id;

	if (ch.op == RR_CONFIG_REMOVE) {
		rr_group_members_remove(&a->members, id);
		return RR_OK;
	}

	return rr_group_members_put(&a->members, id, ch.op == RR_CONFIG_PROMOTE);
}
