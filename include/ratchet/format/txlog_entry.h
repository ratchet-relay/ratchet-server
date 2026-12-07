/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_TXLOG_ENTRY_H
#define RR_TXLOG_ENTRY_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/limits.h"
#include "ratchet/core/status.h"

/*
 * An entry of the transaction log is one block (see format/block.h) with one record. The block
 * header holds the log index (base_offset) and the term (base_seq). The body is: kind (1 byte),
 * flags (1, zero), reserved (2, zero), group id (4), then the payload. One entry per block keeps
 * a truncation on a block boundary, so it never rewrites a block.
 */

#define RR_TXLOG_ENTRY_FIXED_BYTES 8u
#define RR_TXLOG_ENTRY_MAX_BYTES RR_TXN_ENTRY_MAX_BYTES

typedef enum rr_txlog_kind {
	RR_TXLOG_NOOP = 1,    /* a new leader appends one to commit older entries */
	RR_TXLOG_CONFIG = 2,  /* a membership change, opaque to the log */
	RR_TXLOG_PREPARE = 3, /* a transaction made durable, not yet decided */
	RR_TXLOG_COMMIT = 4,
	RR_TXLOG_ABORT = 5,
	RR_TXLOG_TOPIC_CREATE = 6, /* a new topic: format/topic_payload.h */
	RR_TXLOG_ACL = 7,          /* an ACL rule change: format/acl.h */
	RR_TXLOG_CURSOR = 8,       /* subscription cursors: format/cursor.h */
	RR_TXLOG_LEASE = 9,        /* the active role of a subscription: format/lease.h */
	RR_TXLOG_DETACH = 10,      /* the old end of a topic is cut: format/detach_payload.h */
	RR_TXLOG_TOPIC_DROP = 11,  /* a topic is deleted: format/drop_payload.h */
	RR_TXLOG_TOPIC_ALTER = 12, /* topic settings change: format/alter_payload.h */
	RR_TXLOG_TOPIC_EXT = 13,   /* topic extensions change: format/ext_payload.h */
	RR_TXLOG_EXT_FILE = 14,    /* one replicated extension file: format/extfile_payload.h */
	RR_TXLOG_SETTING = 15,     /* a cluster-wide setting: format/setting_payload.h */
	/* Data groups only: they follow the topic table of the cluster group. */
	RR_TXLOG_TOPIC_ATTACH = 16, /* a new or altered topic: format/topic_payload.h */
	RR_TXLOG_TOPIC_DETACH = 17, /* a dropped topic: format/drop_payload.h */
	/* Cluster group only. */
	RR_TXLOG_GROUP_SET = 18,    /* the members and placement of a group: format/group_payload.h */
	RR_TXLOG_FOUNDING_LIST = 19 /* the founding cluster members: format/founding_payload.h */
} rr_txlog_kind_t;

typedef struct rr_txlog_entry {
	uint64_t index; /* set by the log, starts at 1 */
	uint64_t term;
	uint8_t kind;
	uint32_t group_id;
	const uint8_t *payload;
	uint32_t payload_len;
} rr_txlog_entry_t;

size_t rr_txlog_entry_body_len(const rr_txlog_entry_t *e);

/* out has room for rr_txlog_entry_body_len bytes. */
void rr_txlog_entry_encode(const rr_txlog_entry_t *e, uint8_t *out);

/* Fills kind, group id and payload. RR_ERR_CORRUPT for a bad kind, a reserved byte or a length. */
rr_status_t rr_txlog_entry_decode(const uint8_t *body, size_t len, rr_txlog_entry_t *e);

#endif
