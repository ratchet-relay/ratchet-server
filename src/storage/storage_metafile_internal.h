#ifndef RR_STORAGE_METAFILE_INTERNAL_H
#define RR_STORAGE_METAFILE_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"

#define RR_META_MAGIC 0x4D4D5252u /* "RRMM" in file order */
#define RR_META_VERSION 1u
#define RR_META_NAME "meta.mta"
#define RR_META_TMP_NAME "meta.mta.tmp"

/* magic, version, group, term, vote, applied index, commit time, topic count, topic id mark */
#define RR_META_FIXED_BYTES 52u
/* topic id, partition count, next sequence */
#define RR_META_TOPIC_BYTES 16u
/* After the topic fields: name length, encrypted, reserved (2), max message, segment. */
#define RR_META_TOPIC_DEF_BYTES 16u
/* member id, flags, host length, port, then the host bytes. A count (4) comes first. */
#define RR_META_MEMBER_BYTES 8u
/* Bits of the flags byte of a member. Both together are corrupt. */
#define RR_META_MEMBER_VOTING 1u
#define RR_META_MEMBER_READ_ONLY 2u
#define RR_META_MEMBER_FLAGS (RR_META_MEMBER_VOTING | RR_META_MEMBER_READ_ONLY)

/* After the members: table version (8), rule count (4), then each rule. */
#define RR_META_ACL_HEAD_BYTES 12u
/* actions, reserved, principal length (2), topic length (2), reserved (2), then both patterns. */
#define RR_META_ACL_RULE_BYTES 8u
/*
 * After the ACL table: prepared count (4), then each row: index, producer id,
 * transaction sequence, prepare time (8 each), payload length (4), message count (4), principal
 * length (2), reserved (2), then the principal bytes. Then the decided count (4) and each row:
 * index (8), decided time (8), outcome (1), owner hash (8).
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
#define RR_META_LEASE_BYTES 20u
#define RR_META_CURSOR_BYTES 20u
#define RR_META_PREPARED_BYTES 44u
#define RR_META_DECIDED_BYTES 25u
#define RR_META_CRC_BYTES 4u
#define RR_META_DIR_MAX 480u

/* Build <dir>/<name>. RR_ERR_INVALID when dir is too long. */
rr_status_t rr_meta_path(char *buf, size_t cap, const char *dir, const char *name);

#endif
