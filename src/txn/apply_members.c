/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/format/config_payload.h"
#include "ratchet/format/founding_payload.h"
#include "txn_apply_internal.h"

const rr_group_members_t *rr_apply_members(const rr_apply_t *a)
{
	return &a->members;
}

uint64_t rr_apply_founded_index(const rr_apply_t *a)
{
	return a->founded_index;
}

uint64_t rr_apply_members_changed_index(const rr_apply_t *a)
{
	return a->members_changed_index;
}

rr_status_t rr_apply_members_load(rr_apply_t *a, const rr_meta_t *m)
{
	memset(&a->members, 0, sizeof(a->members));
	a->founded_index = 0;
	a->members_changed_index = 0;

	if (m->applied_index != 0) {
		a->members = m->applied_members;
		a->founded_index = m->founded_index;
		a->members_changed_index = m->members_changed_index;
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
	rr_status_t st = RR_OK;

	if (ch.op == RR_CONFIG_REMOVE) {
		rr_group_members_remove(&a->members, id);
	} else {
		st = rr_group_members_put(&a->members, id, ch.op == RR_CONFIG_PROMOTE);
	}

	if (st == RR_OK) {
		a->members_changed_index = e->index;
	}

	return st;
}

rr_status_t rr_apply_members_founding_entry(rr_apply_t *a, const rr_txlog_entry_t *e)
{
	rr_founding_t f;

	if (rr_founding_decode(e->payload, e->payload_len, &f) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	const char *why = a->founded_index != 0                      ? "a founding list is applied"
	                  : f.base_index != a->members_changed_index ? "the members changed since"
	                                                             : NULL;

	if (why != NULL) {
		RR_LOG_WARN("founding list at log index %llu ignored: %s (base = %llu)",
		            (unsigned long long) e->index, why, (unsigned long long) f.base_index);
		return RR_OK;
	}

	a->members = f.members;
	a->founded_index = e->index;
	RR_LOG_INFO("founding list applied (index = %llu, members = %u, voters = %u)",
	            (unsigned long long) e->index, (unsigned) f.members.count,
	            rr_group_members_voter_count(&f.members));
	return RR_OK;
}
