/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_GROUP_PAYLOAD_H
#define RR_GROUP_PAYLOAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/limits.h"
#include "ratchet/core/status.h"

/*
 * The members and placement of a data group, as the cluster group holds them in its group table.
 * The same bytes, the tail, close a GROUP_SET log entry and a group row of meta.mta: per member a
 * node id (4) and flags (1, bit 0 voter), then the zone bytes, then per tag a length (1) and its
 * bytes. The counts and the zone length are in the header of the entry or the row. Little endian.
 *
 * The payload of a GROUP_SET entry (cluster group only): version (1), flags (1, bit 0 all_nodes),
 * member count (1), zone length (1), tag count (1), reserved (3, zero), group id (4), preferred
 * leader (4, 0 = none), base index (8), then the tail. The base index is the changed index of the
 * row that the proposer read: the apply refuses the entry when the row changed since.
 */

/* Raft allows any count. 16 bounds the row; 5 voters keep a quorum write at 3 acks. */
#define RR_GROUP_MEMBERS_MAX 16u
#define RR_GROUP_VOTERS_MAX 5u

/* all_nodes: every cluster member is a member, and only voters are listed. */
#define RR_GROUP_FLAG_ALL_NODES 1u
#define RR_GROUP_MEMBER_VOTER 1u
#define RR_GROUP_MEMBER_BYTES 5u
#define RR_GROUP_TAIL_MAX_BYTES                                                                    \
	(RR_GROUP_MEMBERS_MAX * RR_GROUP_MEMBER_BYTES + RR_ZONE_MAX + RR_TAGS_MAX * (1u + RR_TAG_MAX))

#define RR_GROUP_SET_VERSION 1u
#define RR_GROUP_SET_FIXED_BYTES 24u
#define RR_GROUP_SET_MAX_BYTES (RR_GROUP_SET_FIXED_BYTES + RR_GROUP_TAIL_MAX_BYTES)

_Static_assert(RR_GROUP_MEMBERS_MAX <= 16u, "the voter mask has 16 bits");
_Static_assert(RR_GROUP_SET_MAX_BYTES == 432u, "the GROUP_SET size in the V5-4 plan");

/* Node ids, strictly ascending, each 1 to INT32_MAX. Bit i of voters: ids[i] votes. */
typedef struct rr_group_members {
	uint32_t ids[RR_GROUP_MEMBERS_MAX];
	uint16_t voters;
	uint8_t count;
} rr_group_members_t;

typedef struct rr_group_place {
	rr_group_members_t members;
	uint8_t flags;
	uint8_t tag_count;
	uint32_t preferred_leader;   /* 0 = none */
	char zone[RR_ZONE_MAX + 1u]; /* empty: no zone filter */
	char tags[RR_TAGS_MAX][RR_TAG_MAX + 1u];
} rr_group_place_t;

typedef struct rr_group_set {
	uint32_t group_id;
	uint64_t base_index;
	rr_group_place_t place;
} rr_group_set_t;

/* Count and order of the ids, their range, and no voter bit past the count. */
bool rr_group_members_valid(const rr_group_members_t *m);

/* The number of voters. */
unsigned rr_group_members_voter_count(const rr_group_members_t *m);

/* The index of id, or -1. The ids are ascending: a binary search. */
int rr_group_members_find(const rr_group_members_t *m, uint32_t id);

/* True when id is listed and votes. */
bool rr_group_members_votes(const rr_group_members_t *m, uint32_t id);

/*
 * Insert id with the voter bit, or set the bit of a listed id. RR_ERR_INVALID for an id of 0 or
 * above INT32_MAX, RR_ERR_LIMIT when 16 ids are listed.
 */
rr_status_t rr_group_members_put(rr_group_members_t *m, uint32_t id, bool voter);

/* Remove id. Nothing happens when it is not listed. */
void rr_group_members_remove(rr_group_members_t *m, uint32_t id);

/* m->count members in RR_GROUP_MEMBER_BYTES each. */
void rr_group_members_encode(const rr_group_members_t *m, uint8_t *out);

/* count members from in. RR_ERR_CORRUPT for a count, an order, an id or a flag that is not valid.
 */
rr_status_t rr_group_members_decode(const uint8_t *in, uint8_t count, rr_group_members_t *out);

/*
 * The rules a placement holds by itself: known flags, valid members, 1 to 5 voters (0 only with
 * all_nodes), only voters listed with all_nodes, zone and tags of rr_label_valid, no repeated tag,
 * a preferred leader that is 0 or a listed voter (with all_nodes and no voter listed, any id: the
 * cluster voters are the voters then, and the apply checks it).
 */
bool rr_group_place_valid(const rr_group_place_t *p);

/*
 * The members of a valid placement with these cluster members. Without all_nodes: the listed ids.
 * With all_nodes: every cluster member, the listed ones as voters, or the cluster voters when none
 * is listed. A listed voter that is not a cluster member is left out then.
 */
void rr_group_place_effective(const rr_group_place_t *p, const rr_group_members_t *cluster,
                              rr_group_members_t *out);

size_t rr_group_place_tail_bytes(const rr_group_place_t *p);

/* out has rr_group_place_tail_bytes bytes. p must be valid. */
void rr_group_place_tail_encode(const rr_group_place_t *p, uint8_t *out);

/*
 * Read members, zone and tags from the len bytes at in, with the counts of the header. Sets
 * *used to the bytes read. RR_ERR_CORRUPT for a length, a count or a label that is not valid.
 * Flags and the preferred leader are the caller's.
 */
rr_status_t rr_group_place_tail_decode(const uint8_t *in, size_t len, uint8_t member_count,
                                       uint8_t zone_len, uint8_t tag_count, rr_group_place_t *p,
                                       size_t *used);

/* out has RR_GROUP_SET_MAX_BYTES. RR_ERR_INVALID for a group id of 0 or a placement not valid. */
rr_status_t rr_group_set_encode(const rr_group_set_t *s, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for any violation: version, reserved bytes, group id, the placement, the length.
 */
rr_status_t rr_group_set_decode(const uint8_t *in, size_t len, rr_group_set_t *out);

#endif
