/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_ACL_H
#define RR_ACL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/limits.h"
#include "ratchet/core/status.h"
#include "ratchet/core/topic_name.h"

/*
 * An ACL rule allows a principal to do actions on topics. Principal and topic are patterns: an
 * exact value, or a prefix that ends in '*'. The payload of an ACL log entry is little endian:
 * version (1), reserved (1, zero), row count (2), expected table version (8), then each row:
 * operation (1), actions (1), principal length (2), topic length (2), principal bytes, topic bytes.
 * A REMOVE_PRINCIPAL row has no topic and no actions.
 */

#define RR_ACL_PUBLISH 1u
#define RR_ACL_CONSUME 2u
#define RR_ACL_ADMIN 4u
#define RR_ACL_MONITOR 8u
#define RR_ACL_ACTIONS_ALL 7u    /* the content actions: monitor is never part of "all" */
#define RR_ACL_ACTIONS_VALID 15u /* every bit that a rule may carry */

/*
 * Limits against the standard: a principal pattern is a SPIFFE ID or a prefix of one, so it has the
 * full SPIFFE length. A topic pattern is a topic name or a prefix of one, so it has the topic name
 * length. A rule holds both in fixed arrays: 2,308 bytes, so a full table of RR_ACL_RULES_MAX rules
 * is about 9.4 MB. The 4096 rules are a guess until a benchmark.
 */
#define RR_ACL_PRINCIPAL_MAX RR_SPIFFE_ID_MAX
#define RR_ACL_PRINCIPAL_BYTES (RR_ACL_PRINCIPAL_MAX + 1u)
#define RR_ACL_TOPIC_MAX RR_TOPIC_NAME_MAX
#define RR_ACL_TOPIC_BYTES (RR_ACL_TOPIC_MAX + 1u)
#define RR_ACL_RULES_MAX 4096u

#define RR_ACL_OP_ADD 1u
#define RR_ACL_OP_REMOVE 2u
#define RR_ACL_OP_REMOVE_PRINCIPAL 3u

#define RR_ACL_BATCH_MAX 64u

#define RR_ACL_PAYLOAD_VERSION 1u
#define RR_ACL_PAYLOAD_FIXED_BYTES 12u
#define RR_ACL_ROW_FIXED_BYTES 6u
#define RR_ACL_PAYLOAD_MAX_BYTES                                                                   \
	(RR_ACL_PAYLOAD_FIXED_BYTES +                                                                  \
	 RR_ACL_BATCH_MAX * (RR_ACL_ROW_FIXED_BYTES + RR_ACL_PRINCIPAL_MAX + RR_ACL_TOPIC_MAX))

typedef struct rr_acl_rule {
	char principal[RR_ACL_PRINCIPAL_BYTES];
	char topic[RR_ACL_TOPIC_BYTES];
	uint8_t actions; /* RR_ACL_* bits, at least one */
} rr_acl_rule_t;

typedef struct rr_acl_row {
	uint8_t op; /* RR_ACL_OP_* */
	rr_acl_rule_t rule;
} rr_acl_row_t;

typedef struct rr_acl_change {
	uint64_t expected_version;
	uint32_t count; /* 1 to RR_ACL_BATCH_MAX */
	rr_acl_row_t rows[RR_ACL_BATCH_MAX];
} rr_acl_change_t;

/*
 * Printable ASCII without spaces, '*' only as the last byte. A principal pattern has 1 to
 * RR_ACL_PRINCIPAL_MAX bytes, a topic pattern 1 to RR_ACL_TOPIC_MAX.
 */
bool rr_acl_principal_valid(const char *pattern);
bool rr_acl_topic_valid(const char *pattern);

/* A pattern that ends in '*' matches every value that starts with the bytes before it. */
bool rr_acl_pattern_match(const char *pattern, const char *value);

/*
 * True when topic pattern p covers topic pattern q: every name that q matches, p matches too. A p
 * that ends in '*' covers each q that starts with the bytes before it; any other p covers only
 * itself. So "orders.*" covers "orders.eu.*", "orders.eu" and "orders.*", but not "orders*" or "*".
 */
bool rr_acl_pattern_covers(const char *p, const char *q);

/* RR_ERR_INVALID unless both patterns are valid and actions are a non-empty subset of all. */
rr_status_t rr_acl_rule_check(const rr_acl_rule_t *rule);

/* RR_ERR_INVALID unless the operation fits the row: REMOVE_PRINCIPAL has a valid principal, an
 * empty topic and no actions; ADD and REMOVE have a valid rule. */
rr_status_t rr_acl_row_check(const rr_acl_row_t *row);

/* RR_ERR_INVALID for a bad count, operation or row. out has RR_ACL_PAYLOAD_MAX_BYTES. */
rr_status_t rr_acl_payload_encode(const rr_acl_change_t *c, uint8_t *out, size_t *len);

/*
 * RR_ERR_CORRUPT for any violation: version, reserved byte, count, operation, lengths or row. *out
 * is zeroed on an error.
 */
rr_status_t rr_acl_payload_decode(const uint8_t *in, size_t len, rr_acl_change_t *out);

#endif
