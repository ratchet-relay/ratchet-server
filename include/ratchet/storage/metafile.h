#ifndef RR_METAFILE_H
#define RR_METAFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/limits.h"
#include "ratchet/core/status.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/format/acl.h"
#include "ratchet/format/cert_payload.h"
#include "ratchet/format/group_payload.h"
#include "ratchet/format/principal_hash.h"
#include "ratchet/format/topic_payload.h"

/*
 * The local metadata file of one consensus group: <dir>/meta.mta, next to the transaction log. It
 * holds the Raft term and vote, and the checkpoint of the apply step: the applied index, the last
 * commit time, the next sequence of each topic and the next offset of each partition, all as of the
 * last rr_apply_sync. It is local state, never replicated, and not encrypted (no message content).
 *
 * Format: magic, version, fields, topics, CRC32C over everything before it. All integers are
 * little-endian. A save writes meta.mta.tmp, syncs it, renames it over meta.mta and syncs the
 * folder, so a crash leaves the old file or the new file. Write order for compaction: sync the
 * segments, save the checkpoint, then call rr_txlog_drop_before.
 *
 * An rr_meta_t owns its heap memory. One thread owns it. Node ids are above 0: voted_for 0 means
 * no vote.
 */

/*
 * A guess with room: the cluster group holds a full ACL table (about 9.5 MB) and a full certificate
 * table (about 8.8 MB).
 */
#define RR_META_MAX_BYTES (32u * 1024u * 1024u)

typedef struct rr_meta_topic {
	uint32_t topic_id;
	uint32_t partition_count;
	uint64_t next_seq;      /* at least 1 */
	uint64_t *next_offsets; /* partition_count values */
	/*
	 * partition_count values: the byte length of the open segment file of each partition at the
	 * checkpoint. 0 means none was recorded. Otherwise at least RR_FILE_HEADER_BYTES.
	 */
	uint64_t *active_bytes;
	/* The config from TOPIC_CREATE. An empty name means none was saved (a caller-made topic). */
	char name[RR_TOPIC_NAME_MAX];
	uint32_t group_id; /* 0 when no config was saved */
	uint8_t encrypted;
	uint32_t max_message_bytes;
	uint64_t segment_bytes;
	uint64_t retention_ms; /* 0 keeps for ever */
	uint32_t settings_version;
	uint32_t ext_version; /* 0 when no config was saved */
	uint32_t ext_count;   /* the extensions enabled on the topic */
	rr_topic_ext_t exts[RR_TOPIC_EXTS_MAX];
	/* Messages below this sequence are gone for every consumer. At least 1. */
	uint64_t first_seq;
} rr_meta_topic_t;

#define RR_META_MEMBERS_MAX 16u
_Static_assert(RR_META_MEMBERS_MAX == RR_GROUP_MEMBERS_MAX, "one member limit for a group");

/* A node of the group as of the applied index. This node has port 0 and no host. */
typedef struct rr_meta_member {
	uint32_t id;
	uint8_t voting;
	uint8_t read_only; /* never set with voting */
	uint16_t port;
	char host[RR_NODE_HOST_MAX + 1];
} rr_meta_member_t;

/* A prepared transaction as of applied_index. The PREPARE payload stays in the log. */
typedef struct rr_meta_prepared {
	uint64_t index; /* the transaction id: log index of the PREPARE entry */
	uint64_t producer_id;
	uint64_t txn_seq;
	uint64_t prepare_ts_us;
	uint32_t payload_len;
	uint32_t msg_count;
	uint8_t owner[RR_PRINCIPAL_HASH_BYTES]; /* rr_principal_hash of the preparing client */
} rr_meta_prepared_t;

/*
 * A decided transaction still inside the retention window. outcome: 1 or 2. owner is
 * the principal hash of the preparing client.
 */
typedef struct rr_meta_decided {
	uint64_t index;
	uint64_t decided_ts_us;
	uint8_t outcome;
	uint8_t owner[RR_PRINCIPAL_HASH_BYTES];
} rr_meta_decided_t;

#define RR_META_CURSORS_MAX 65536u

/* A replicated subscription cursor as of applied_index. */
typedef struct rr_meta_cursor {
	uint32_t topic_id;
	uint32_t generation;
	uint64_t value;
	char name[RR_TOPIC_NAME_MAX];
} rr_meta_cursor_t;

#define RR_META_LEASES_MAX 65536u

/* The active role of a subscription as of applied_index. */
typedef struct rr_meta_lease {
	uint32_t topic_id;
	uint32_t owner_node;
	uint64_t owner_session;
	char name[RR_TOPIC_NAME_MAX];
} rr_meta_lease_t;

/* A cluster-wide setting as a key and a value. The server owns the meaning of the keys. */
#define RR_META_SETTINGS_MAX 64u

typedef struct rr_meta_setting {
	uint16_t key; /* not 0, at most once */
	uint64_t value;
} rr_meta_setting_t;

/* Data groups besides the default one. A guess until the benchmark. */
#define RR_META_GROUPS_MAX 256u

typedef struct rr_meta_group {
	uint32_t id; /* above RR_GROUP_DEFAULT_ID */
	char name[RR_TOPIC_NAME_MAX];
	uint64_t changed_index; /* the cluster log index that last wrote the row */
	rr_group_place_t place; /* rr_group_place_valid */
} rr_meta_group_t;

typedef struct rr_meta {
	uint32_t group_id;
	uint64_t term;
	uint64_t voted_for;
	uint64_t applied_index;    /* 0 for a new log */
	uint64_t last_commit_time; /* microseconds, 0 when nothing was committed */
	/* The highest topic id ever used, never lowered. At least the largest id in topics. */
	uint32_t topic_id_hwm;
	size_t topic_count;
	rr_meta_topic_t *topics;
	size_t topic_cap;
	/* The group members as of applied_index. Empty for a node that never saved any. */
	rr_meta_member_t members[RR_META_MEMBERS_MAX];
	size_t member_count;
	uint64_t members_index; /* cluster log index of the member list, 0 as founded */
	/*
	 * The members as of applied_index, changed only by CONFIG entries in log order: the same on
	 * every node at the same index. members above is the Raft view, which can be ahead of it.
	 */
	rr_group_members_t applied_members;
	/* The cluster-wide settings. Empty for a node that never saved any. */
	rr_meta_setting_t settings[RR_META_SETTINGS_MAX];
	size_t setting_count;
	/* The ACL table as of applied_index. Version 0 and no rules for a new node. */
	uint64_t acl_version;
	rr_acl_rule_t *acl_rules;
	size_t acl_count;
	/* Both tables are sorted by index. Empty for a node with no prepared transaction.
	 */
	rr_meta_prepared_t *prepared;
	size_t prepared_count;
	rr_meta_decided_t *decided;
	size_t decided_count;
	/* Sorted by topic id, then name. Empty for a node with no cursor. */
	rr_meta_cursor_t *cursors;
	size_t cursor_count;
	/* Cursors acked at this node and not yet replicated, same order. Local state. */
	rr_meta_cursor_t *local_cursors;
	size_t local_cursor_count;
	/* Sorted by topic id, then name. Empty for a node with no lease. */
	rr_meta_lease_t *leases;
	size_t lease_count;
	/* Cluster group only. Sorted by id. The default group has no row. */
	rr_meta_group_t *groups;
	size_t group_count;
	uint32_t group_id_hwm; /* the highest group id ever used, never lowered. At least 1 */
	/*
	 * Cluster group only: the client certificates seen, sorted by rr_meta_cert_cmp. Each name
	 * points into cert_names. cert_version is the log index of the last CERT_SEEN applied.
	 */
	uint64_t cert_version;
	rr_cert_row_t *certs;
	size_t cert_count;
	char *cert_names;
	/*
	 * Local state: the log was committed up to here when this node joined the group. 0 for a
	 * founder, UINT64_MAX while it is not known yet.
	 */
	uint64_t join_floor;
} rr_meta_t;

/* A new state: term, vote and checkpoint zero, no topics. */
void rr_meta_init(rr_meta_t *m, uint32_t group_id);
void rr_meta_free(rr_meta_t *m);

/*
 * Add a topic, or replace the values of a topic with the same id. The offsets are copied.
 * RR_ERR_INVALID for a zero partition count, a next_seq of 0 or NULL offsets.
 */
rr_status_t rr_meta_set_topic(rr_meta_t *m, uint32_t topic_id, uint64_t next_seq,
                              uint32_t partition_count, const uint64_t *next_offsets);

/*
 * Remove a topic. The mark topic_id_hwm stays, so the id is never used again. RR_ERR_NOT_FOUND
 * for an unknown topic.
 */
rr_status_t rr_meta_remove_topic(rr_meta_t *m, uint32_t topic_id);

/*
 * Set the open segment file lengths of a topic, one per partition. RR_ERR_NOT_FOUND for an unknown
 * topic. RR_ERR_INVALID for a count that is not the partition count, or a value between 1 and
 * RR_FILE_HEADER_BYTES - 1. Rewriting the offsets with rr_meta_set_topic clears them to 0.
 */
rr_status_t rr_meta_set_topic_active_bytes(rr_meta_t *m, uint32_t topic_id, const uint64_t *bytes,
                                           uint32_t count);

/*
 * Store the TOPIC_CREATE config of a topic that rr_meta_set_topic already added, with the same
 * partition count. RR_ERR_NOT_FOUND for an unknown topic, RR_ERR_INVALID for a bad definition.
 */
rr_status_t rr_meta_set_topic_def(rr_meta_t *m, const rr_topic_def_t *def);

/*
 * Replace the ACL table: copies the rules. RR_ERR_INVALID for more than RR_ACL_RULES_MAX rules or
 * a rule that rr_acl_rule_check refuses.
 */
rr_status_t rr_meta_set_acl(rr_meta_t *m, uint64_t version, const rr_acl_rule_t *rules,
                            size_t count);

/*
 * Replace the prepared table: copies the rows. RR_ERR_INVALID for rows that are not in ascending
 * index order, or an owner of all zero bytes.
 */
rr_status_t rr_meta_set_prepared(rr_meta_t *m, const rr_meta_prepared_t *rows, size_t count);

/* Replace the decided table. RR_ERR_INVALID for an order that is not ascending or a bad outcome. */
rr_status_t rr_meta_set_decided(rr_meta_t *m, const rr_meta_decided_t *rows, size_t count);

/*
 * Replace the cursor table: copies the rows. RR_ERR_INVALID for more than RR_META_CURSORS_MAX rows,
 * rows that are not in ascending order of topic id and name, a topic id of 0 or a bad name.
 */
rr_status_t rr_meta_set_cursors(rr_meta_t *m, const rr_meta_cursor_t *rows, size_t count);

/* Replace the local cursors. The same rules as rr_meta_set_cursors. */
rr_status_t rr_meta_set_local_cursors(rr_meta_t *m, const rr_meta_cursor_t *rows, size_t count);

/*
 * Replace the lease table: copies the rows. RR_ERR_INVALID for more than RR_META_LEASES_MAX rows,
 * rows that are not in ascending order of topic id and name, a topic id, node or session of 0 or a
 * bad name.
 */
rr_status_t rr_meta_set_leases(rr_meta_t *m, const rr_meta_lease_t *rows, size_t count);

/*
 * Replace the group table: copies the rows. RR_ERR_INVALID for more than RR_META_GROUPS_MAX rows,
 * ids that do not ascend from above RR_GROUP_DEFAULT_ID up to hwm, a bad name or a placement that
 * rr_group_place_valid refuses.
 */
rr_status_t rr_meta_set_groups(rr_meta_t *m, uint32_t hwm, const rr_meta_group_t *rows,
                               size_t count);

/* Below 0, 0 or above 0 as row a orders before b: by kind, then name bytes, then fingerprint. */
int rr_meta_cert_cmp(const rr_cert_row_t *a, const rr_cert_row_t *b);

/*
 * Replace the certificate table: copies the rows and their names. RR_ERR_INVALID for more than
 * RR_CERT_ROWS_MAX rows, a row that rr_cert_row_valid refuses, rows not strictly ascending by
 * rr_meta_cert_cmp, two rows with one kind and fingerprint, or more than RR_CERT_PER_PRINCIPAL_MAX
 * leaf rows of one principal.
 */
rr_status_t rr_meta_set_certs(rr_meta_t *m, uint64_t version, const rr_cert_row_t *rows,
                              size_t count);

/* RR_ERR_NOT_FOUND for an unknown topic, RR_ERR_INVALID for a first sequence of 0. */
rr_status_t rr_meta_set_topic_first_seq(rr_meta_t *m, uint32_t topic_id, uint64_t first_seq);

/* Fills *out and returns true when the topic has a saved config. */
bool rr_meta_topic_def(const rr_meta_topic_t *t, rr_topic_def_t *out);

/* Returns NULL when the topic is not in the state. */
const rr_meta_topic_t *rr_meta_find_topic(const rr_meta_t *m, uint32_t topic_id);

/* dir must exist. At most 480 bytes. RR_ERR_INVALID when the state is bigger than the file limit.
 */
rr_status_t rr_meta_save(const char *dir, const rr_meta_t *m);

/*
 * *out is a new state for group_id in every case, and is filled on RR_OK. RR_ERR_NOT_FOUND means
 * no file: a new node. RR_ERR_CORRUPT for a bad magic, version, length or CRC, or a file of
 * another group. A stale meta.mta.tmp from a crash is ignored. Free *out with rr_meta_free.
 */
rr_status_t rr_meta_load(const char *dir, uint32_t group_id, rr_meta_t *out);

#endif
