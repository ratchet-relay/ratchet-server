#ifndef RR_STORAGE_METAFILE_INTERNAL_H
#define RR_STORAGE_METAFILE_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/format/group_payload.h"
#include "ratchet/format/principal_hash.h"

#define RR_META_MAGIC 0x4D4D5252u /* "RRMM" in file order */
#define RR_META_VERSION 1u
#define RR_META_NAME "meta.mta"
#define RR_META_TMP_NAME "meta.mta.tmp"

/*
 * magic, version, group, term, vote, applied index, commit time, topic count, topic id mark,
 * members index
 */
#define RR_META_FIXED_BYTES 60u
/* topic id, partition count, next sequence */
#define RR_META_TOPIC_BYTES 16u
/* After the topic fields: name length, encrypted, reserved (2), max message, segment, group. */
#define RR_META_TOPIC_DEF_BYTES 20u
/* member id, flags, host length, port, then the host bytes. A count (4) comes first. */
#define RR_META_MEMBER_BYTES 8u
/* Bits of the flags byte of a member. Both together are corrupt. */
#define RR_META_MEMBER_VOTING 1u
#define RR_META_MEMBER_READ_ONLY 2u
#define RR_META_MEMBER_FLAGS (RR_META_MEMBER_VOTING | RR_META_MEMBER_READ_ONLY)

/* After the members: a count (4), then each setting: key (2), value (8). */
#define RR_META_SETTING_BYTES 10u

/* After the settings: table version (8), rule count (4), then each rule. */
#define RR_META_ACL_HEAD_BYTES 12u
/* actions, reserved, principal length (2), topic length (2), reserved (2), then both patterns. */
#define RR_META_ACL_RULE_BYTES 8u
/*
 * After the ACL table: prepared count (4), then each row: index, producer id,
 * transaction sequence, prepare time (8 each), payload length (4), message count (4), owner hash
 * (32). Then the decided count (4) and each row: index (8), decided time (8), outcome (1), owner
 * hash (32).
 */
/*
 * After the decided table: cursor count (4), then each row: topic id (4), generation
 * (4), value (8), name length (1), reserved (3), then the name bytes. A second table
 * of the same layout follows: the local cursors.
 */
/*
 * After the local cursors: lease count (4), then each row: topic id (4), owner node (4),
 * owner session (8), name length (1), reserved (3), then the name bytes.
 */
/*
 * After the lease table: one row for each topic, in topic order (the count is the topic
 * count): first sequence (8), retention in milliseconds (8), settings version (4), reserved (4).
 */
#define RR_META_TOPIC_RETENTION_BYTES 24u
/*
 * After the retention rows: join floor (8), group id mark (4), group count (4), then each group:
 * id (4), name length (1), flags (1), member count (1), zone length (1), tag count (1), reserved
 * (3), preferred leader (4), changed index (8), the name bytes, then the tail of
 * format/group_payload.h. At the end: the applied member count (1) and the members (5 each).
 */
#define RR_META_GROUPS_HEAD_BYTES 16u
/*
 * After the applied members: certificate table version (8), row count (4), then each row in the
 * layout of format/cert_payload.h.
 */
#define RR_META_CERTS_HEAD_BYTES 12u
#define RR_META_GROUP_BYTES 24u
#define RR_META_GROUP_MAX_BYTES                                                                    \
	(RR_META_GROUP_BYTES + RR_TOPIC_NAME_MAX - 1u + RR_GROUP_TAIL_MAX_BYTES)

_Static_assert(RR_META_GROUP_MAX_BYTES == 687u, "the row size in the V5-4 plan");
#define RR_META_LEASE_BYTES 20u
#define RR_META_CURSOR_BYTES 20u
#define RR_META_PREPARED_BYTES 72u
#define RR_META_DECIDED_BYTES 49u
#define RR_META_CRC_BYTES 4u
#define RR_META_DIR_MAX 480u

/* True when the owner is all zero bytes: "unknown", never stored for a prepared row. */
static inline bool rr_meta_owner_unknown(const uint8_t *owner)
{
	uint8_t any = 0;

	for (size_t k = 0; k < RR_PRINCIPAL_HASH_BYTES; k++) {
		any |= owner[k];
	}

	return any == 0;
}

/* Build <dir>/<name>. RR_ERR_INVALID when dir is too long. */
rr_status_t rr_meta_path(char *buf, size_t cap, const char *dir, const char *name);

#endif
