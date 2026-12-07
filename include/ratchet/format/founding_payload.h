/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_FOUNDING_PAYLOAD_H
#define RR_FOUNDING_PAYLOAD_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/format/group_payload.h"

/*
 * The payload of a FOUNDING_LIST entry (cluster group only): version (1), member count (1),
 * reserved (2, zero), base index (8), then per member a node id (4) and flags (1, bit 0 voter), as
 * in format/group_payload.h. Little endian. The base index is the log index of the last CONFIG
 * entry that the proposer applied, 0 for none: the apply refuses the entry when it differs.
 */

#define RR_FOUNDING_VERSION 1u
#define RR_FOUNDING_FIXED_BYTES 12u
#define RR_FOUNDING_MAX_BYTES                                                                      \
	(RR_FOUNDING_FIXED_BYTES + RR_GROUP_MEMBERS_MAX * RR_GROUP_MEMBER_BYTES)

_Static_assert(RR_FOUNDING_MAX_BYTES == 92u, "the FOUNDING_LIST size in the V5-4b2 plan");

typedef struct rr_founding {
	uint64_t base_index;
	rr_group_members_t members; /* 1 to 16 ids, at least one voter */
} rr_founding_t;

/* out has RR_FOUNDING_MAX_BYTES. RR_ERR_INVALID for members that are not valid or have no voter. */
rr_status_t rr_founding_encode(const rr_founding_t *f, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for any violation: version, reserved bytes, the members, the length. */
rr_status_t rr_founding_decode(const uint8_t *in, size_t len, rr_founding_t *out);

#endif
