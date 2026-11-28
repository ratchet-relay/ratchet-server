#ifndef RR_STORAGE_METAFILE_INTERNAL_H
#define RR_STORAGE_METAFILE_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "core/status.h"

#define RR_META_MAGIC 0x4D4D5252u /* "RRMM" in file order */
/* 2 adds the members, 3 the config of each topic, 4 the ACL table, 5 the prepared and decided
 * tables, 6 the cursor table, 7 the local cursors, 8 the lease table, 9 the owner hash of a decided
 * row, 10 the first sequence and the retention of each topic. Older files still load */
#define RR_META_VERSION 10u
#define RR_META_NAME "meta.rrm"
#define RR_META_TMP_NAME "meta.rrm.tmp"

/* magic, version, group, term, vote, applied index, commit time, topic count */
#define RR_META_FIXED_BYTES 48u
/* topic id, partition count, next sequence */
#define RR_META_TOPIC_BYTES 16u
/* Version 3, after the topic fields: name length, encrypted, reserved (2), max message, segment. */
#define RR_META_TOPIC_DEF_BYTES 16u
/* member id, voting, host length, port, then the host bytes. A count (4) comes first. */
#define RR_META_MEMBER_BYTES 8u
/* Version 4, after the members: table version (8), rule count (4), then each rule. */
#define RR_META_ACL_HEAD_BYTES 12u
/* actions, reserved, principal length (2), topic length (2), reserved (2), then both patterns. */
#define RR_META_ACL_RULE_BYTES 8u
/*
 * Version 5, after the ACL table: prepared count (4), then each row: index, producer id,
 * transaction sequence, prepare time (8 each), payload length (4), message count (4), principal
 * length (2), reserved (2), then the principal bytes. Then the decided count (4) and each row:
 * index (8), decided time (8), outcome (1).
 */
/*
 * Version 6, after the decided table: cursor count (4), then each row: topic id (4), generation
 * (4), value (8), name length (1), reserved (3), then the name bytes. Version 7 adds a second table
 * of the same layout after it: the local cursors.
 */
/*
 * Version 8, after the local cursors: lease count (4), then each row: topic id (4), owner node (4),
 * owner session (8), name length (1), reserved (3), then the name bytes.
 */
/*
 * Version 10, after the lease table: one row for each topic, in topic order (the count is the topic
 * count): first sequence (8), retention in milliseconds (8). A file of an older version has first
 * sequence 1 and retention 0 for every topic.
 */
#define RR_META_TOPIC_RETENTION_BYTES 16u
#define RR_META_LEASE_BYTES 20u
#define RR_META_CURSOR_BYTES 20u
#define RR_META_PREPARED_BYTES 44u
/* A decided row: version 5 to 8 stop after the outcome, version 9 adds the owner hash (8). */
#define RR_META_DECIDED_V5_BYTES 17u
#define RR_META_DECIDED_BYTES 25u
#define RR_META_CRC_BYTES 4u
#define RR_META_DIR_MAX 480u

/* Build <dir>/<name>. RR_ERR_INVALID when dir is too long. */
rr_status_t rr_meta_path(char *buf, size_t cap, const char *dir, const char *name);

#endif
