#ifndef RR_ACL_H
#define RR_ACL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"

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
#define RR_ACL_ACTIONS_ALL 7u   /* the content actions: monitor is never part of "all" */
#define RR_ACL_ACTIONS_VALID 15u /* every bit that a rule may carry */

#define RR_ACL_PATTERN_MAX 256u
#define RR_ACL_PATTERN_BYTES (RR_ACL_PATTERN_MAX + 1u)
#define RR_ACL_RULES_MAX 4096u

#define RR_ACL_OP_ADD 1u
#define RR_ACL_OP_REMOVE 2u
#define RR_ACL_OP_REMOVE_PRINCIPAL 3u

#define RR_ACL_BATCH_MAX 64u

#define RR_ACL_PAYLOAD_VERSION 1u
#define RR_ACL_PAYLOAD_FIXED_BYTES 12u
#define RR_ACL_ROW_FIXED_BYTES 6u
#define RR_ACL_PAYLOAD_MAX_BYTES \
	(RR_ACL_PAYLOAD_FIXED_BYTES +  \
	 RR_ACL_BATCH_MAX * (RR_ACL_ROW_FIXED_BYTES + 2u * RR_ACL_PATTERN_MAX))

typedef struct rr_acl_rule {
	char principal[RR_ACL_PATTERN_BYTES];
	char topic[RR_ACL_PATTERN_BYTES];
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

/* Printable ASCII without spaces, 1 to RR_ACL_PATTERN_MAX bytes, '*' only as the last byte. */
bool rr_acl_pattern_valid(const char *pattern);

/* A pattern that ends in '*' matches every value that starts with the bytes before it. */
bool rr_acl_pattern_match(const char *pattern, const char *value);

/* RR_ERR_INVALID unless both patterns are valid and actions are a non-empty subset of all. */
rr_status_t rr_acl_rule_check(const rr_acl_rule_t *rule);

/* RR_ERR_INVALID unless the operation fits the row: REMOVE_PRINCIPAL has a valid principal, an
 * empty topic and no actions; ADD and REMOVE have a valid rule. */
rr_status_t rr_acl_row_check(const rr_acl_row_t *row);

/* RR_ERR_INVALID for a bad count, operation or row. out has RR_ACL_PAYLOAD_MAX_BYTES. */
rr_status_t rr_acl_payload_encode(const rr_acl_change_t *c, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for any violation: version, reserved byte, count, operation, lengths or row. */
rr_status_t rr_acl_payload_decode(const uint8_t *in, size_t len, rr_acl_change_t *out);

#endif
