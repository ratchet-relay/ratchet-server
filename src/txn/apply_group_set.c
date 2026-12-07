/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/log.h"
#include "txn_apply_internal.h"

/* Nodes added, removed or with a changed voter bit, between two member lists. */
static unsigned touched(const rr_group_members_t *was, const rr_group_members_t *now)
{
	unsigned n = 0;

	for (uint8_t i = 0; i < was->count; i++) {
		int at = rr_group_members_find(now, was->ids[i]);

		n += at < 0 || rr_group_members_votes(was, was->ids[i]) !=
		                   rr_group_members_votes(now, was->ids[i])
		         ? 1u
				 : 0u;
	}

	for (uint8_t i = 0; i < now->count; i++) {
		n += rr_group_members_find(was, now->ids[i]) < 0 ? 1u : 0u;
	}

	return n;
}

/* NULL when the new placement may replace the row, else the rule it breaks. */
static const char *refusal(const rr_apply_t *a, const rr_meta_group_t *row, const rr_group_set_t *s)
{
	const rr_group_members_t *cluster = &a->members;
	rr_group_members_t was;
	rr_group_members_t now;

	if (s->base_index != row->changed_index) {
		return "the row changed since the base index";
	}

	for (uint8_t i = 0; i < s->place.members.count; i++) {
		if (rr_group_members_find(cluster, s->place.members.ids[i]) < 0) {
			return "a listed node is not a cluster member";
		}
	}

	rr_group_place_effective(&row->place, cluster, &was);
	rr_group_place_effective(&s->place, cluster, &now);

	if (s->place.preferred_leader != 0 &&
	    !rr_group_members_votes(&now, s->place.preferred_leader)) {
		return "the preferred leader is not a voter";
	}

	for (uint8_t i = 0; i < was.count; i++) {
		if (rr_group_members_votes(&was, was.ids[i]) &&
		    rr_group_members_find(&now, was.ids[i]) < 0) {
			return "a voter would be removed";
		}
	}

	return touched(&was, &now) > 1 ? "more than one node changes" : NULL;
}

static rr_meta_group_t *find_row(rr_apply_t *a, uint32_t id)
{
	for (size_t i = 0; i < a->group_count; i++) {
		if (a->groups[i].id == id) {
			return &a->groups[i];
		}
	}

	return NULL;
}

rr_status_t rr_apply_group_set_entry(rr_apply_t *a, const rr_txlog_entry_t *e)
{
	rr_group_set_t s;

	if (rr_group_set_decode(e->payload, e->payload_len, &s) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	rr_meta_group_t *row = find_row(a, s.group_id);
	const char *why = a->founded_index == 0 ? "the founding list is not applied"
	                  : row == NULL         ? "no such group"
	                                        : refusal(a, row, &s);

	if (why != NULL) {
		RR_LOG_WARN("group set at log index %llu ignored: %s (group = %u)",
		            (unsigned long long) e->index, why, (unsigned) s.group_id);
		return RR_OK;
	}

	row->place = s.place;
	row->changed_index = e->index;
	RR_LOG_INFO("group members set (group = %u, members = %u, voters = %u)", (unsigned) s.group_id,
	            (unsigned) s.place.members.count, rr_group_members_voter_count(&s.place.members));
	return RR_OK;
}
