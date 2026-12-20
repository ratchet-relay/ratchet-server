/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_VOTEFILE_H
#define RR_VOTEFILE_H

#include <stdint.h>

#include "ratchet/core/status.h"

/*
 * The Raft term, vote and join floor of one consensus group: <dir>/vote.mta, next to meta.mta. The
 * Raft thread of the group is its only writer, and a vote is on disk before it is answered. It is
 * local state, never replicated and never part of a snapshot. meta.mta keeps zeros in its fields
 * of the same name.
 *
 * Format (36 bytes): version (4), group id (4), term (8), voted_for (8), join floor (8), CRC32C
 * (4) over the bytes before it. Little-endian. A save writes vote.mta.tmp, syncs it, renames it
 * over vote.mta and syncs the folder, so a crash leaves the old file or the new one.
 *
 * Node ids are above 0: voted_for 0 means no vote.
 */
typedef struct rr_vote {
	uint32_t group_id;
	uint64_t term;
	uint64_t voted_for;
	/*
	 * The log was committed up to here when this node joined the group. 0 for a founder,
	 * UINT64_MAX while it is not known yet.
	 */
	uint64_t join_floor;
} rr_vote_t;

/* Term 0, no vote, join floor 0. */
void rr_vote_init(rr_vote_t *v, uint32_t group_id);

/*
 * out->group_id names the group (rr_vote_init). RR_ERR_NOT_FOUND when there is no file,
 * RR_ERR_CORRUPT for a bad length, version or CRC, or a file of another group. On an error *out is
 * rr_vote_init of that group. A stale vote.mta.tmp from a crash is ignored.
 */
rr_status_t rr_vote_load(const char *dir, rr_vote_t *out);

/* dir must exist. At most 480 bytes. */
rr_status_t rr_vote_save(const char *dir, const rr_vote_t *v);

#endif
