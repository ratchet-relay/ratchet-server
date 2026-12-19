/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_NET_CLIENT_FRAME_H
#define RR_NET_CLIENT_FRAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/format/acl.h"
#include "ratchet/format/record.h"
#include "ratchet/net/protocol.h"

/*
 * Bodies of the client frames (layouts in net/protocol.h). Encoders write into out and return the
 * body length. Decoders check every length against the bytes given and need an exact length. A
 * whole frame is a header (net/frame.h) and a body: rr_net_client_frame_build joins them.
 */

/* The longest ACL_CHANGE body. */
#define RR_NET_ACL_CHANGE_MAX                                                                      \
	(RR_NET_ACL_CHANGE_FIXED +                                                                     \
	 RR_NET_ACL_BATCH_MAX *                                                                        \
	     (RR_NET_ACL_ROW_FIXED + RR_NET_ACL_PRINCIPAL_MAX + RR_NET_ACL_TOPIC_MAX))

/* The longest reply body: an ACL rule with the longest patterns. */
#define RR_NET_CLIENT_REPLY_MAX                                                                    \
	(RR_NET_ACL_RULE_FIXED + RR_NET_ACL_PRINCIPAL_MAX + RR_NET_ACL_TOPIC_MAX)

_Static_assert(RR_NET_CLIENT_REPLY_MAX >= RR_NET_REDIRECT_FIXED + RR_NET_HOST_MAX,
               "a redirect fits in a reply");
_Static_assert(RR_NET_CLIENT_REPLY_MAX >= RR_NET_PUBLISH_OK_FIXED + RR_NET_PUBLISH_COUNT_MAX,
               "a publish reply fits in a reply");

/* A topic name has at most 127 bytes, as in core/topic_name.h. */
#define RR_NET_TOPIC_NAME_BYTES 255u

_Static_assert(RR_NET_CLIENT_REPLY_MAX >= RR_NET_TOPIC_DROP_OK_FIXED + RR_NET_TOPIC_NAME_BYTES,
               "a drop reply fits in a reply");

typedef struct rr_net_client_hello {
	uint16_t version;
	uint32_t caps;
} rr_net_client_hello_t;

typedef struct rr_net_server_hello {
	uint16_t version;
	uint32_t caps;
	uint64_t session_id; /* also the producer id */
	uint32_t max_message_bytes;
	uint32_t max_frame_bytes; /* the largest body of a client frame */
	uint32_t txn_max_bytes;
	uint32_t txn_max_messages;
	uint32_t txn_timeout_ms;
	uint32_t max_in_flight; /* requests a client may send before it reads a reply */
	uint16_t flags;         /* RR_NET_SERVER_HELLO_DEPRECATED or 0 */
	uint16_t last_version;  /* nonzero exactly when DEPRECATED is set */
} rr_net_server_hello_t;

typedef struct rr_net_version_refused {
	uint16_t min; /* at least 1 */
	uint16_t max; /* at least min */
} rr_net_version_refused_t;

typedef struct rr_net_error {
	uint32_t request_id;
	uint16_t code; /* rr_net_error_code_t */
} rr_net_error_t;

typedef struct rr_net_redirect {
	uint32_t request_id;
	uint64_t term;
	uint16_t port;
	char host[RR_NET_HOST_MAX + 1];
	uint32_t group_id;
	uint8_t role; /* RR_NET_REDIRECT_LEADER or RR_NET_REDIRECT_MEMBER */
} rr_net_redirect_t;

/*
 * A node address in a client frame: port not 0, host 1 to RR_NET_HOST_MAX bytes of letters,
 * digits and . - : _ (an IPv6 address without brackets). host need not end in a NUL.
 */
bool rr_net_member_address_valid(const char *host, size_t host_len, uint16_t port);

/* A list of extension names, at most RR_NET_EXTS_MAX, each a valid extension name and unique. */
typedef struct rr_net_ext_names {
	uint8_t count;
	char name[RR_NET_EXTS_MAX][RR_NET_EXT_NAME_BYTES + 1];
} rr_net_ext_names_t;

/* The longest TOPIC_CREATE and TOPIC_EXT bodies. */
#define RR_NET_EXT_NAMES_MAX_BYTES (RR_NET_EXTS_MAX * (1u + RR_NET_EXT_NAME_BYTES))
#define RR_NET_EXT_LOADED_MAX_BYTES (1u + RR_NET_EXT_NAMES_MAX_BYTES)
#define RR_NET_TOPIC_CREATE_MAX_BYTES                                                              \
	(RR_NET_TOPIC_CREATE_FIXED + 2u * RR_NET_TOPIC_NAME_BYTES + RR_NET_EXT_NAMES_MAX_BYTES)
#define RR_NET_TOPIC_INFO_MAX_BYTES                                                                \
	(RR_NET_TOPIC_INFO_FIXED + 2u * RR_NET_TOPIC_NAME_BYTES + RR_NET_EXT_NAMES_MAX_BYTES)
#define RR_NET_TOPIC_EXT_MAX_BYTES                                                                 \
	(RR_NET_TOPIC_EXT_FIXED + RR_NET_TOPIC_NAME_BYTES + 2u * RR_NET_EXT_NAMES_MAX_BYTES)

typedef struct rr_net_topic_create {
	uint32_t request_id;
	uint32_t partition_count;
	uint64_t segment_bytes;
	uint64_t max_message_bytes;
	uint64_t retention_ms; /* 0 takes the default, UINT64_MAX keeps for ever */
	uint8_t encryption;    /* RR_NET_ENC_* */
	char name[RR_NET_TOPIC_NAME_BYTES + 1];
	rr_net_ext_names_t exts;                 /* extensions to enable at create */
	bool force;                              /* skip the check that every member has them */
	bool new_group;                          /* make the group with the topic */
	char group[RR_NET_TOPIC_NAME_BYTES + 1]; /* "" for the default group */
} rr_net_topic_create_t;

typedef struct rr_net_topic_ext {
	uint32_t request_id;
	uint16_t flags; /* RR_NET_EXT_* bits */
	uint32_t expected_version;
	char name[RR_NET_TOPIC_NAME_BYTES + 1];
	rr_net_ext_names_t enable;
	rr_net_ext_names_t disable;
} rr_net_topic_ext_t;

typedef struct rr_net_ext_command {
	uint32_t request_id;
	char ext[RR_NET_EXT_NAME_BYTES + 1];
	char op[RR_NET_EXT_OP_BYTES + 1];
	char topic[RR_NET_TOPIC_NAME_BYTES + 1]; /* empty for a GLOBAL op */
	const uint8_t *body;                     /* decoded: points into the frame body */
	size_t body_len;
} rr_net_ext_command_t;

typedef struct rr_net_ext_command_ok {
	uint32_t request_id;
	uint32_t code;
	char text[RR_NET_EXT_TEXT_BYTES]; /* an error only */
	const uint8_t *reply;             /* decoded: points into the frame body */
	size_t reply_len;
} rr_net_ext_command_ok_t;

typedef struct rr_net_ext_rejected {
	uint32_t request_id;
	uint32_t code; /* at least 1 */
	char ext[RR_NET_EXT_NAME_BYTES + 1];
	char text[RR_NET_EXT_TEXT_BYTES];
} rr_net_ext_rejected_t;

typedef struct rr_net_health_ok {
	uint32_t request_id;
	uint8_t state; /* RR_NET_HEALTH_STATE_* */
	uint32_t reasons;
} rr_net_health_ok_t;

typedef struct rr_net_topic_ext_ok {
	uint32_t request_id;
	uint16_t flags;
	uint64_t index; /* 0 for a dry run or a change that alters nothing */
	uint32_t topic_id;
	uint32_t ext_version;
	uint32_t added;
	uint32_t removed;
	uint32_t enabled; /* extensions enabled after the change */
} rr_net_topic_ext_ok_t;

typedef struct rr_net_topic_list {
	uint32_t request_id;
	uint32_t index;
	char pattern[RR_NET_ACL_TOPIC_MAX + 1]; /* empty lists every topic the principal may see */
} rr_net_topic_list_t;

typedef struct rr_net_topic_info {
	uint32_t request_id;
	uint32_t total;
	uint32_t index;
	uint32_t topic_id; /* 0 when index is past the end */
	uint32_t partition_count;
	uint32_t max_message_bytes;
	uint64_t segment_bytes;
	uint64_t retention_ms;
	uint64_t messages;
	uint8_t encrypted;
	uint32_t settings_version; /* 0 when index is past the end */
	uint32_t ext_version;      /* 0 when index is past the end */
	char name[RR_NET_TOPIC_NAME_BYTES + 1];
	char group[RR_NET_TOPIC_NAME_BYTES + 1]; /* the data group, empty when index is past the end */
	rr_net_ext_names_t exts;                 /* the enabled extensions */
} rr_net_topic_info_t;

typedef struct rr_net_topic_drop {
	uint32_t request_id;
	uint16_t flags; /* RR_NET_DROP_* bits */
	char name[RR_NET_TOPIC_NAME_BYTES + 1];
} rr_net_topic_drop_t;

typedef struct rr_net_topic_drop_ok {
	uint32_t request_id;
	uint16_t flags;
	uint64_t index; /* 0 for a dry run */
	uint32_t topic_id;
	uint32_t partitions;
	uint64_t messages;
	uint64_t bytes;
	uint32_t acl_rules;
	uint32_t consumers;
	uint32_t cursors;
	uint32_t staged_txns;
	uint32_t prepared_txns;
	uint64_t group_bytes;                    /* 0 when the group stays */
	char group[RR_NET_TOPIC_NAME_BYTES + 1]; /* the group that is deleted, "" when it stays */
} rr_net_topic_drop_ok_t;

typedef struct rr_net_topic_alter {
	uint32_t request_id;
	uint16_t flags; /* RR_NET_ALTER_* flag bits */
	uint32_t mask;  /* RR_NET_ALTER_* mask bits */
	uint32_t expected_version;
	uint32_t max_message_bytes;
	uint64_t segment_bytes;
	uint64_t retention_ms; /* 0 keeps for ever */
	char name[RR_NET_TOPIC_NAME_BYTES + 1];
} rr_net_topic_alter_t;

typedef struct rr_net_topic_alter_ok {
	uint32_t request_id;
	uint16_t flags;
	uint64_t index; /* 0 for a dry run or a change that alters nothing */
	uint32_t topic_id;
	uint32_t settings_version;
	uint32_t changed;
	uint32_t reductions;
	uint64_t old_retention_ms;
	uint64_t new_retention_ms;
	uint32_t old_max_message_bytes;
	uint32_t new_max_message_bytes;
	uint64_t old_segment_bytes;
	uint64_t new_segment_bytes;
	uint32_t detach_files;
	uint64_t detach_bytes;
	uint64_t detach_messages;
} rr_net_topic_alter_ok_t;

typedef struct rr_net_topic_create_ok {
	uint32_t request_id;
	uint32_t topic_id;
	uint64_t index;
} rr_net_topic_create_ok_t;

typedef struct rr_net_acl_change {
	uint32_t request_id;
	rr_acl_change_t change;
} rr_net_acl_change_t;

typedef struct rr_net_acl_ok {
	uint32_t request_id;
	uint64_t version;
	uint64_t index;
} rr_net_acl_ok_t;

typedef struct rr_net_acl_list {
	uint32_t request_id;
	uint32_t index;
	char principal[RR_NET_ACL_PRINCIPAL_MAX + 1]; /* empty lists every rule */
} rr_net_acl_list_t;

typedef struct rr_net_acl_rule {
	uint32_t request_id;
	uint64_t version;
	uint32_t total;
	uint32_t index;
	uint8_t actions; /* 0 when index is past the end */
	char principal[RR_NET_ACL_PRINCIPAL_MAX + 1];
	char topic[RR_NET_ACL_TOPIC_MAX + 1];
} rr_net_acl_rule_t;

typedef struct rr_net_begin {
	uint32_t request_id;
	char topic[RR_NET_TOPIC_NAME_BYTES + 1];
} rr_net_begin_t;

#define RR_NET_BEGIN_MAX (RR_NET_BEGIN_FIXED + RR_NET_TOPIC_NAME_BYTES)

typedef struct rr_net_begin_ok {
	uint32_t request_id;
	uint32_t timeout_ms;
} rr_net_begin_ok_t;

/* COMMIT and ROLLBACK carry the same body. An all-zero id means the open transaction. */
typedef struct rr_net_txn_ref {
	uint32_t request_id;
	uint8_t id[RR_NET_TXN_ID_BYTES];
} rr_net_txn_ref_t;

typedef struct rr_net_commit_ok {
	uint32_t request_id;
	uint64_t index;
} rr_net_commit_ok_t;

typedef struct rr_net_publish {
	uint32_t request_id;
	uint8_t mode; /* RR_NET_PUBLISH_* */
	uint8_t ack;  /* RR_NET_ACK_* */
	uint16_t count;
} rr_net_publish_t;

/* Walks the messages of a PUBLISH body. The record points into the body. */
typedef struct rr_net_publish_iter {
	const uint8_t *in;
	size_t len;
	size_t pos;
	uint16_t left;
} rr_net_publish_iter_t;

typedef struct rr_net_publish_msg {
	char topic[RR_NET_TOPIC_NAME_BYTES + 1];
	rr_record_t rec;
	const uint8_t *record_bytes; /* the encoded record, as sent */
	size_t record_len;
} rr_net_publish_msg_t;

void rr_net_client_hello_encode(const rr_net_client_hello_t *m, uint8_t *out);
rr_status_t rr_net_client_hello_decode(const uint8_t *body, size_t len, rr_net_client_hello_t *out);

void rr_net_server_hello_encode(const rr_net_server_hello_t *m, uint8_t *out);
rr_status_t rr_net_server_hello_decode(const uint8_t *body, size_t len, rr_net_server_hello_t *out);

/* The version word of a SERVER_HELLO alone: it names the layout of the rest. */
rr_status_t rr_net_server_hello_version(const uint8_t *body, size_t len, uint16_t *version);

/*
 * The SERVER_HELLO flags and last version for a connection that agreed on version agreed with a
 * node of version node: DEPRECATED when agreed is of an older major than node.
 */
void rr_net_server_hello_deprecation(uint16_t agreed, uint16_t node, uint16_t *flags,
                                     uint16_t *last_version);

void rr_net_version_refused_encode(const rr_net_version_refused_t *m,
                                   uint8_t out[RR_NET_VERSION_REFUSED_BYTES]);
rr_status_t rr_net_version_refused_decode(const uint8_t *body, size_t len,
                                          rr_net_version_refused_t *out);

void rr_net_error_encode(const rr_net_error_t *m, uint8_t *out);
rr_status_t rr_net_error_decode(const uint8_t *body, size_t len, rr_net_error_t *out);

/* RR_ERR_INVALID when the host is longer than RR_NET_HOST_MAX. */
rr_status_t rr_net_redirect_encode(const rr_net_redirect_t *m, uint8_t *out, size_t *len);
rr_status_t rr_net_redirect_decode(const uint8_t *body, size_t len, rr_net_redirect_t *out);

/*
 * Each name as length (1) and bytes. out has RR_NET_EXT_NAMES_MAX_BYTES bytes. RR_ERR_INVALID for a
 * bad or repeated name or a count above RR_NET_EXTS_MAX.
 */
rr_status_t rr_net_ext_names_encode(const rr_net_ext_names_t *n, uint8_t *out, size_t *len);

/*
 * Read count names from in (avail bytes) and set used to the bytes read. RR_ERR_CORRUPT for a bad
 * or repeated name, a count above RR_NET_EXTS_MAX or too few bytes.
 */
rr_status_t rr_net_ext_names_decode(const uint8_t *in, size_t avail, uint8_t count,
                                    rr_net_ext_names_t *out, size_t *used);

/* The body of an EXT_LOADED frame. out has RR_NET_EXT_LOADED_MAX_BYTES bytes. RR_ERR_INVALID as
 * rr_net_ext_names_encode. The decode returns RR_ERR_CORRUPT for any bad or trailing byte. */
rr_status_t rr_net_ext_loaded_encode(const rr_net_ext_names_t *n, uint8_t *out, size_t *len);
rr_status_t rr_net_ext_loaded_decode(const uint8_t *body, size_t len, rr_net_ext_names_t *out);

/* out has RR_NET_TOPIC_CREATE_MAX_BYTES bytes. RR_ERR_INVALID for a long name or a bad extension.
 */
rr_status_t rr_net_topic_create_encode(const rr_net_topic_create_t *m, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a wrong length or a reserved field that is not zero. The name is unchecked. */
rr_status_t rr_net_topic_create_decode(const uint8_t *body, size_t len, rr_net_topic_create_t *out);

void rr_net_topic_create_ok_encode(const rr_net_topic_create_ok_t *m, uint8_t *out);
rr_status_t rr_net_topic_create_ok_decode(const uint8_t *body, size_t len,
                                          rr_net_topic_create_ok_t *out);

/* out has RR_NET_ACL_CHANGE_MAX bytes. RR_ERR_INVALID for a bad count, operation or row. */
rr_status_t rr_net_acl_change_encode(const rr_net_acl_change_t *m, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a wrong length, a reserved field that is not zero or a row that is not valid.
 */
rr_status_t rr_net_acl_change_decode(const uint8_t *body, size_t len, rr_net_acl_change_t *out);

void rr_net_acl_ok_encode(const rr_net_acl_ok_t *m, uint8_t *out);
rr_status_t rr_net_acl_ok_decode(const uint8_t *body, size_t len, rr_net_acl_ok_t *out);

/* out has RR_NET_ACL_LIST_FIXED + RR_NET_ACL_PRINCIPAL_MAX bytes. RR_ERR_INVALID for a bad filter.
 */
rr_status_t rr_net_acl_list_encode(const rr_net_acl_list_t *m, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a wrong length, a reserved field that is not zero or a bad filter. */
rr_status_t rr_net_acl_list_decode(const uint8_t *body, size_t len, rr_net_acl_list_t *out);

/* out has FIXED + RR_NET_ACL_PRINCIPAL_MAX + RR_NET_ACL_TOPIC_MAX bytes. RR_ERR_INVALID for a
 * pattern that is too long.
 */
rr_status_t rr_net_acl_rule_encode(const rr_net_acl_rule_t *m, uint8_t *out, size_t *len);
rr_status_t rr_net_acl_rule_decode(const uint8_t *body, size_t len, rr_net_acl_rule_t *out);

/* out has RR_NET_TOPIC_LIST_FIXED + RR_NET_ACL_TOPIC_MAX bytes. RR_ERR_INVALID for a bad pattern.
 */
rr_status_t rr_net_topic_list_encode(const rr_net_topic_list_t *m, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a wrong length, a reserved field that is not zero or a bad pattern. */
rr_status_t rr_net_topic_list_decode(const uint8_t *body, size_t len, rr_net_topic_list_t *out);

/* out has RR_NET_TOPIC_INFO_MAX_BYTES bytes. RR_ERR_INVALID for a long name or a bad extension. */
rr_status_t rr_net_topic_info_encode(const rr_net_topic_info_t *m, uint8_t *out, size_t *len);
rr_status_t rr_net_topic_info_decode(const uint8_t *body, size_t len, rr_net_topic_info_t *out);

/* out has RR_NET_TOPIC_DROP_FIXED + RR_NET_TOPIC_NAME_BYTES bytes. RR_ERR_INVALID for a bad name or
 * flags. */
rr_status_t rr_net_topic_drop_encode(const rr_net_topic_drop_t *m, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a wrong length, an unknown flag bit or a name that is not a topic name. */
rr_status_t rr_net_topic_drop_decode(const uint8_t *body, size_t len, rr_net_topic_drop_t *out);

/* out has RR_NET_TOPIC_DROP_OK_FIXED + RR_NET_TOPIC_NAME_BYTES bytes. */
void rr_net_topic_drop_ok_encode(const rr_net_topic_drop_ok_t *m, uint8_t *out, size_t *len);

/*
 * RR_ERR_CORRUPT for a wrong length, a reserved field that is not zero, an unknown flag bit, a bad
 * group name or group bytes with no name.
 */
rr_status_t rr_net_topic_drop_ok_decode(const uint8_t *body, size_t len,
                                        rr_net_topic_drop_ok_t *out);

/*
 * out has RR_NET_TOPIC_ALTER_FIXED + RR_NET_TOPIC_NAME_BYTES bytes. RR_ERR_INVALID for a bad name,
 * an unknown flag or mask bit, an empty mask, or a value that is set without its mask bit.
 */
rr_status_t rr_net_topic_alter_encode(const rr_net_topic_alter_t *m, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for any of the above or a wrong length. */
rr_status_t rr_net_topic_alter_decode(const uint8_t *body, size_t len, rr_net_topic_alter_t *out);

/*
 * out has RR_NET_TOPIC_EXT_MAX_BYTES bytes. RR_ERR_INVALID for a bad topic or extension name, a
 * flag that is not defined, no name at all or a name in both lists.
 */
rr_status_t rr_net_topic_ext_encode(const rr_net_topic_ext_t *m, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a wrong length, a reserved field that is not zero or any rule above. */
rr_status_t rr_net_topic_ext_decode(const uint8_t *body, size_t len, rr_net_topic_ext_t *out);

/*
 * EXT_COMMAND. cap is the room in out: RR_NET_EXT_COMMAND_FIXED, the three names and the body.
 * RR_ERR_INVALID for a bad name or op, a body that is too long or too little room.
 */
rr_status_t rr_net_ext_command_encode(const rr_net_ext_command_t *m, uint8_t *out, size_t cap,
                                      size_t *len);

/* RR_ERR_CORRUPT for a wrong length, a bad name, op or topic, or a body above the limit. */
rr_status_t rr_net_ext_command_decode(const uint8_t *body, size_t len, rr_net_ext_command_t *out);

/*
 * EXT_COMMAND_OK. RR_ERR_INVALID when the code is 0 and there is a text, when it is above 0 and
 * there is a reply, for a text of 256 bytes or more, a reply above the limit or too little room.
 */
rr_status_t rr_net_ext_command_ok_encode(const rr_net_ext_command_ok_t *m, uint8_t *out, size_t cap,
                                         size_t *len);
rr_status_t rr_net_ext_command_ok_decode(const uint8_t *body, size_t len,
                                         rr_net_ext_command_ok_t *out);

/*
 * EXT_REJECTED. out has RR_NET_EXT_REJECTED_FIXED + RR_NET_EXT_NAME_BYTES + RR_NET_EXT_TEXT_BYTES
 * bytes. RR_ERR_INVALID for code 0, a bad extension name or a text of 256 bytes or more.
 */
rr_status_t rr_net_ext_rejected_encode(const rr_net_ext_rejected_t *m, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a wrong length, a reserved byte that is not zero or any rule above. */
rr_status_t rr_net_ext_rejected_decode(const uint8_t *body, size_t len, rr_net_ext_rejected_t *out);

/* HEALTH. out has RR_NET_HEALTH_BYTES bytes. */
void rr_net_health_encode(uint32_t request_id, uint8_t out[RR_NET_HEALTH_BYTES]);

/* RR_ERR_CORRUPT for a wrong length. */
rr_status_t rr_net_health_decode(const uint8_t *body, size_t len, uint32_t *request_id);

/* HEALTH_OK. out has RR_NET_HEALTH_OK_BYTES bytes. RR_ERR_INVALID for a state above unhealthy. */
rr_status_t rr_net_health_ok_encode(const rr_net_health_ok_t *m,
                                    uint8_t out[RR_NET_HEALTH_OK_BYTES]);

/* RR_ERR_CORRUPT for a wrong length, a state above unhealthy or a reserved byte that is not zero.
 */
rr_status_t rr_net_health_ok_decode(const uint8_t *body, size_t len, rr_net_health_ok_t *out);

/* The cluster-wide settings. Each field has a key id and a range in protocol.h. */
typedef struct rr_net_settings {
	uint64_t max_frame_bytes;
	uint64_t max_inflight_appends;
	uint64_t min_voters;
	uint64_t max_groups; /* data groups, the default one included */
} rr_net_settings_t;

/* Bytes of an encoded settings block. */
#define RR_NET_SETTINGS_BYTES (1u + RR_NET_SETTINGS_COUNT * RR_NET_SETTING_ENTRY_BYTES)

/* Every field at its default. */
void rr_net_settings_default(rr_net_settings_t *s);

/* Set one field by key. RR_ERR_INVALID for an unknown key or a value outside its range. */
rr_status_t rr_net_settings_set(rr_net_settings_t *s, uint16_t key, uint64_t value);

/* The key and value of setting number index (0 to RR_NET_SETTINGS_COUNT - 1), else RR_ERR_INVALID.
 */
rr_status_t rr_net_settings_entry(const rr_net_settings_t *s, size_t index, uint16_t *key,
                                  uint64_t *value);

/* RR_ERR_INVALID for a value outside its range. out has RR_NET_SETTINGS_BYTES bytes. */
rr_status_t rr_net_settings_encode(const rr_net_settings_t *s, uint8_t out[RR_NET_SETTINGS_BYTES]);

/* RR_ERR_CORRUPT for a wrong length, an unknown or repeated key, a missing key or a value out of
 * range. */
rr_status_t rr_net_settings_decode(const uint8_t *body, size_t len, rr_net_settings_t *out);

/* SETTING_SET. out has RR_NET_SETTING_SET_BYTES bytes. */
void rr_net_setting_set_encode(uint32_t request_id, uint16_t key, uint64_t value,
                               uint8_t out[RR_NET_SETTING_SET_BYTES]);

/* RR_ERR_CORRUPT for a wrong length or a key of 0. The value range is checked by the node. */
rr_status_t rr_net_setting_set_decode(const uint8_t *body, size_t len, uint32_t *request_id,
                                      uint16_t *key, uint64_t *value);

/* SETTING_OK. out has RR_NET_SETTING_OK_BYTES bytes. */
void rr_net_setting_ok_encode(uint32_t request_id, uint8_t flags,
                              uint8_t out[RR_NET_SETTING_OK_BYTES]);

/* RR_ERR_CORRUPT for a wrong length or a flag that is not defined. */
rr_status_t rr_net_setting_ok_decode(const uint8_t *body, size_t len, uint32_t *request_id,
                                     uint8_t *flags);

typedef struct rr_net_node_row {
	int32_t id;
	uint8_t flags; /* RR_NET_NODE_VOTING, _LEADER, _SELF, _READ_ONLY */
	uint8_t state; /* RR_NET_HEALTH_STATE_* or RR_NET_NODE_STATE_UNKNOWN */
	uint16_t port;
	uint32_t reasons;
	uint32_t age_ms; /* RR_NET_NODE_AGE_NONE for no report */
	char host[RR_NET_HOST_MAX + 1];
} rr_net_node_row_t;

typedef struct rr_net_node_list_ok {
	uint32_t request_id;
	uint32_t count; /* at most RR_NET_NODES_MAX */
	rr_net_settings_t settings;
	rr_net_node_row_t rows[RR_NET_NODES_MAX];
} rr_net_node_list_ok_t;

/* NODE_LIST. out has RR_NET_NODE_LIST_BYTES bytes. */
void rr_net_node_list_encode(uint32_t request_id, uint8_t out[RR_NET_NODE_LIST_BYTES]);

/* RR_ERR_CORRUPT for a wrong length. */
rr_status_t rr_net_node_list_decode(const uint8_t *body, size_t len, uint32_t *request_id);

/*
 * NODE_LIST_OK. out has RR_NET_NODE_LIST_OK_MAX bytes. RR_ERR_INVALID for too many rows, a state
 * that is not known, a host above RR_NET_HOST_MAX bytes or a row with unknown flag bits or the
 * GROUP_NOT_OPEN bit.
 */
rr_status_t rr_net_node_list_ok_encode(const rr_net_node_list_ok_t *m, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a wrong length or any rule above. */
rr_status_t rr_net_node_list_ok_decode(const uint8_t *body, size_t len, rr_net_node_list_ok_t *out);

/* The longest GROUP_INFO body: the longest name, zone and tags, and 16 members. */
#define RR_NET_GROUP_INFO_MAX                                                                      \
	(RR_NET_GROUP_INFO_FIXED + RR_NET_TOPIC_NAME_BYTES + RR_NET_ZONE_MAX +                         \
	 RR_NET_TAGS_MAX * (1u + RR_NET_TAG_MAX) +                                                     \
	 RR_NET_NODES_MAX * (RR_NET_NODE_ROW_FIXED + RR_NET_HOST_MAX))

_Static_assert(RR_NET_GROUP_INFO_MAX <= RR_NET_MAX_FRAME_BYTES_MIN,
               "a group fits in the smallest max_frame_bytes");

typedef struct rr_net_group_list {
	uint32_t request_id;
	uint32_t index;
} rr_net_group_list_t;

typedef struct rr_net_group_info {
	uint32_t request_id;
	uint32_t count; /* groups this node knows, the cluster group included */
	uint32_t index;
	uint64_t cluster_applied;
	int32_t leader; /* 0 when unknown */
	uint32_t topic_count;
	uint64_t txlog_bytes;
	uint8_t flags;        /* RR_NET_GROUP_* */
	uint8_t member_count; /* at most RR_NET_NODES_MAX */
	uint8_t tag_count;    /* at most RR_NET_TAGS_MAX */
	char name[RR_NET_TOPIC_NAME_BYTES + 1];
	char zone[RR_NET_ZONE_MAX + 1];
	char tags[RR_NET_TAGS_MAX][RR_NET_TAG_MAX + 1];
	rr_net_node_row_t members[RR_NET_NODES_MAX];
} rr_net_group_info_t;

/* GROUP_LIST. out has RR_NET_GROUP_LIST_BYTES bytes. */
void rr_net_group_list_encode(const rr_net_group_list_t *m, uint8_t out[RR_NET_GROUP_LIST_BYTES]);

/* RR_ERR_CORRUPT for a wrong length. */
rr_status_t rr_net_group_list_decode(const uint8_t *body, size_t len, rr_net_group_list_t *out);

/*
 * GROUP_INFO. out has RR_NET_GROUP_INFO_MAX bytes. RR_ERR_INVALID for an unknown flag bit, more
 * than 16 members or 8 tags, a name, zone or tag that is too long, an empty tag, or a member row
 * that breaks the NODE_LIST_OK rules.
 */
rr_status_t rr_net_group_info_encode(const rr_net_group_info_t *m, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a wrong length, a reserved field that is not zero, or any rule above. */
rr_status_t rr_net_group_info_decode(const uint8_t *body, size_t len, rr_net_group_info_t *out);

/*
 * Room for the longest NODE_HEALTH body: every data group led, every one affected, the longest zone
 * and tags. No body is that long: a group is led or affected, never both.
 */
#define RR_NET_NODE_HEALTH_MAX                                                                     \
	(RR_NET_NODE_HEALTH_FIXED + RR_NET_MAX_GROUPS_MAX * RR_NET_NODE_HEALTH_LED_BYTES +             \
	 RR_NET_MAX_GROUPS_MAX * RR_NET_NODE_HEALTH_AFFECTED_BYTES + RR_NET_ZONE_MAX +                 \
	 RR_NET_TAGS_MAX * (1u + RR_NET_TAG_MAX))

_Static_assert(RR_NET_NODE_HEALTH_MAX <= RR_NET_AUX_BODY_MAX, "a health report fits an aux frame");

typedef struct rr_net_node_led {
	uint64_t term;
	uint32_t group_id;
} rr_net_node_led_t;

typedef struct rr_net_node_health {
	uint32_t reasons;
	uint32_t affected[RR_NET_MAX_GROUPS_MAX]; /* data groups that list the node and are not open */
	uint16_t hosted;                          /* data groups open on the node */
	uint16_t led_count;                       /* entries of the led array */
	uint16_t affected_count;
	uint8_t state;
	uint8_t tag_count;
	char zone[RR_NET_ZONE_MAX + 1]; /* "" for the node's host */
	char tags[RR_NET_TAGS_MAX][RR_NET_TAG_MAX + 1];
} rr_net_node_health_t;

/*
 * NODE_HEALTH. led has led_count entries. out has RR_NET_NODE_HEALTH_MAX bytes. RR_ERR_INVALID
 * for a state above unhealthy, a count above its limit, a group id that is 0 or not above the one
 * before in its list, a term of 0, an affected group that is also led, an affected list without
 * the GROUP_NOT_OPEN reason or that reason without the list or with the ok state, a zone or tag
 * that is not a label, or a repeated tag.
 */
rr_status_t rr_net_node_health_encode(const rr_net_node_health_t *m, const rr_net_node_led_t *led,
                                      uint8_t *out, size_t *len);

/*
 * led has RR_NET_MAX_GROUPS_MAX entries. RR_ERR_CORRUPT for a wrong length, a reserved byte that
 * is not zero, or any rule above. out and led are unspecified on an error.
 */
rr_status_t rr_net_node_health_decode(const uint8_t *body, size_t len, rr_net_node_health_t *out,
                                      rr_net_node_led_t *led);

typedef struct rr_net_sample {
	uint32_t request_id;
	uint32_t budget; /* bytes, 0 for the server default */
	char name[RR_NET_TOPIC_NAME_BYTES + 1];
} rr_net_sample_t;

/* count 0 has no entry. The record pointers point into the caller's or the input buffer. */
typedef struct rr_net_sample_ok {
	uint32_t request_id;
	uint8_t count; /* 0 or 1 */
	uint8_t flags; /* RR_NET_SAMPLE_VALUE_OMITTED */
	uint64_t sequence;
	uint64_t commit_time_us;
	uint32_t value_size; /* the real size of the value, also when it is omitted */
	rr_record_t rec;
	const uint8_t *record_bytes; /* set by the decoder */
	size_t record_len;           /* set by the decoder */
} rr_net_sample_ok_t;

/* out has RR_NET_SAMPLE_FIXED + RR_NET_TOPIC_NAME_BYTES bytes. RR_ERR_INVALID for a bad name. */
rr_status_t rr_net_sample_encode(const rr_net_sample_t *m, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a wrong length, non-zero flags, an empty or invalid name. */
rr_status_t rr_net_sample_decode(const uint8_t *body, size_t len, rr_net_sample_t *out);

/*
 * SAMPLE_OK. RR_ERR_INVALID for a count above 1, an unknown flag, flags or fields set with a count
 * of 0, an omitted value that is not empty, a value size that differs from the value, or a record
 * with a delta. RR_ERR_NOMEM for a cap that is too small.
 */
rr_status_t rr_net_sample_ok_encode(const rr_net_sample_ok_t *m, uint8_t *out, size_t cap,
                                    size_t *len);

/* RR_ERR_CORRUPT for a wrong length or any rule above. */
rr_status_t rr_net_sample_ok_decode(const uint8_t *body, size_t len, rr_net_sample_ok_t *out);

typedef struct rr_net_member_add {
	uint32_t request_id;
	uint16_t port; /* not 0 */
	uint8_t flags; /* RR_NET_MEMBER_READ_ONLY */
	char host[RR_NET_HOST_MAX + 1];
} rr_net_member_add_t;

/* MEMBER_PROMOTE and MEMBER_REMOVE share this body: the address of the member. */
typedef struct rr_net_member_change {
	uint32_t request_id;
	uint16_t port; /* not 0 */
	char host[RR_NET_HOST_MAX + 1];
} rr_net_member_change_t;

/*
 * MEMBER_ADD. out has RR_NET_MEMBER_ADD_FIXED + RR_NET_HOST_MAX bytes. RR_ERR_INVALID for
 * port 0, an unknown flag, or an empty, long or badly spelled host (no brackets).
 */
rr_status_t rr_net_member_add_encode(const rr_net_member_add_t *m, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a wrong length or any rule above. */
rr_status_t rr_net_member_add_decode(const uint8_t *body, size_t len, rr_net_member_add_t *out);

/*
 * out has RR_NET_MEMBER_CHANGE_FIXED + RR_NET_HOST_MAX bytes. RR_ERR_INVALID for port 0 or
 * an empty, long or badly spelled host.
 */
rr_status_t rr_net_member_change_encode(const rr_net_member_change_t *m, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a wrong length or any rule above. */
rr_status_t rr_net_member_change_decode(const uint8_t *body, size_t len,
                                        rr_net_member_change_t *out);

/* MEMBER_OK. out has RR_NET_MEMBER_OK_BYTES bytes. */
void rr_net_member_ok_encode(uint32_t request_id, int32_t node_id,
                             uint8_t out[RR_NET_MEMBER_OK_BYTES]);

/* RR_ERR_CORRUPT for a wrong length or a node id below 1. */
rr_status_t rr_net_member_ok_decode(const uint8_t *body, size_t len, uint32_t *request_id,
                                    int32_t *node_id);

typedef struct rr_net_leader_transfer {
	uint32_t request_id;
	uint16_t port; /* 0 with an empty host: the leader picks */
	char host[RR_NET_HOST_MAX + 1];
	char group[RR_NET_TOPIC_NAME_BYTES + 1]; /* 1 to 255 bytes */
} rr_net_leader_transfer_t;

typedef struct rr_net_leader_transfer_ok {
	uint32_t request_id;
	int32_t node_id; /* at least 1 */
	uint64_t term;
} rr_net_leader_transfer_ok_t;

/*
 * LEADER_TRANSFER. out has RR_NET_LEADER_TRANSFER_FIXED + RR_NET_HOST_MAX + RR_NET_TOPIC_NAME_BYTES
 * bytes. RR_ERR_INVALID for an empty or long group name, a port without a host or the other way
 * round, or a badly spelled host.
 */
rr_status_t rr_net_leader_transfer_encode(const rr_net_leader_transfer_t *m, uint8_t *out,
                                          size_t *len);

/* RR_ERR_CORRUPT for a wrong length, a NUL in the group name or any rule above. */
rr_status_t rr_net_leader_transfer_decode(const uint8_t *body, size_t len,
                                          rr_net_leader_transfer_t *out);

/* LEADER_TRANSFER_OK. node_id is at least 1. */
void rr_net_leader_transfer_ok_encode(const rr_net_leader_transfer_ok_t *m,
                                      uint8_t out[RR_NET_LEADER_TRANSFER_OK_BYTES]);

/* RR_ERR_CORRUPT for a wrong length or a node id below 1. */
rr_status_t rr_net_leader_transfer_ok_decode(const uint8_t *body, size_t len,
                                             rr_net_leader_transfer_ok_t *out);

typedef struct rr_net_found_node {
	uint16_t port; /* not 0 */
	char host[RR_NET_HOST_MAX + 1];
} rr_net_found_node_t;

typedef struct rr_net_found_prepare {
	uint32_t request_id;
	uint8_t voters; /* 2 to count */
	uint8_t count;  /* RR_NET_FOUND_NODES_MIN to RR_NET_FOUND_NODES_MAX */
	rr_net_settings_t settings;
	rr_net_found_node_t nodes[RR_NET_FOUND_NODES_MAX];
} rr_net_found_prepare_t;

/* Most bytes of a FOUND_PREPARE body. */
#define RR_NET_FOUND_PREPARE_MAX                                                                   \
	(RR_NET_FOUND_PREPARE_FIXED + RR_NET_SETTINGS_BYTES +                                          \
	 RR_NET_FOUND_NODES_MAX * (RR_NET_FOUND_NODE_FIXED + RR_NET_HOST_MAX))

/*
 * FOUND_PREPARE. out has RR_NET_FOUND_PREPARE_MAX bytes. RR_ERR_INVALID for a voter count
 * below 2 or above the node count, a node count outside 3 to 16, a bad address (as MEMBER_ADD)
 * or an address that is listed twice.
 */
rr_status_t rr_net_found_prepare_encode(const rr_net_found_prepare_t *m, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a wrong length or any rule above. */
rr_status_t rr_net_found_prepare_decode(const uint8_t *body, size_t len,
                                        rr_net_found_prepare_t *out);

/* The digest that FOUND_COMMIT carries for an encoded FOUND_PREPARE body (len at least 4). */
uint32_t rr_net_found_digest(const uint8_t *prepare_body, size_t len);

void rr_net_found_commit_encode(uint32_t request_id, uint32_t digest,
                                uint8_t out[RR_NET_FOUND_COMMIT_BYTES]);

/* RR_ERR_CORRUPT for a wrong length. */
rr_status_t rr_net_found_commit_decode(const uint8_t *body, size_t len, uint32_t *request_id,
                                       uint32_t *digest);

/* FOUND_ABORT and FOUND_OK: the request id only. out has RR_NET_FOUND_ID_BYTES bytes. */
void rr_net_found_id_encode(uint32_t request_id, uint8_t out[RR_NET_FOUND_ID_BYTES]);

/* RR_ERR_CORRUPT for a wrong length. */
rr_status_t rr_net_found_id_decode(const uint8_t *body, size_t len, uint32_t *request_id);

/* Only the fixed part of EXT_COMMAND_OK, for a caller that writes the reply in place. */
void rr_net_ext_command_ok_head_encode(uint32_t request_id, uint32_t code, size_t text_len,
                                       size_t reply_len, uint8_t out[RR_NET_EXT_COMMAND_OK_FIXED]);

/* out has RR_NET_TOPIC_EXT_OK_BYTES bytes. */
void rr_net_topic_ext_ok_encode(const rr_net_topic_ext_ok_t *m, uint8_t *out);

/* RR_ERR_CORRUPT for a wrong length or a reserved field that is not zero. */
rr_status_t rr_net_topic_ext_ok_decode(const uint8_t *body, size_t len, rr_net_topic_ext_ok_t *out);

/* out has RR_NET_TOPIC_ALTER_OK_BYTES bytes. */
void rr_net_topic_alter_ok_encode(const rr_net_topic_alter_ok_t *m, uint8_t *out);

/* RR_ERR_CORRUPT for a wrong length, a reserved field that is not zero or an unknown bit. */
rr_status_t rr_net_topic_alter_ok_decode(const uint8_t *body, size_t len,
                                         rr_net_topic_alter_ok_t *out);

/* out has RR_NET_BEGIN_MAX bytes. RR_ERR_INVALID for a topic name that is not valid. */
rr_status_t rr_net_begin_encode(const rr_net_begin_t *m, uint8_t *out, size_t *len);
rr_status_t rr_net_begin_decode(const uint8_t *body, size_t len, rr_net_begin_t *out);

void rr_net_begin_ok_encode(const rr_net_begin_ok_t *m, uint8_t *out);
rr_status_t rr_net_begin_ok_decode(const uint8_t *body, size_t len, rr_net_begin_ok_t *out);

void rr_net_txn_ref_encode(const rr_net_txn_ref_t *m, uint8_t *out);
rr_status_t rr_net_txn_ref_decode(const uint8_t *body, size_t len, rr_net_txn_ref_t *out);

void rr_net_prepare_encode(uint32_t request_id, uint8_t *out);
rr_status_t rr_net_prepare_decode(const uint8_t *body, size_t len, uint32_t *request_id);

/* PREPARE_OK has the layout of a transaction reference: request id and the transaction id. */
void rr_net_prepare_ok_encode(const rr_net_txn_ref_t *m, uint8_t *out);
rr_status_t rr_net_prepare_ok_decode(const uint8_t *body, size_t len, rr_net_txn_ref_t *out);

/* A transaction id is the group id (4) and the log index (8) of the PREPARE entry. */
void rr_net_txn_id_make(uint32_t group_id, uint64_t index, uint8_t id[RR_NET_TXN_ID_BYTES]);
void rr_net_txn_id_split(const uint8_t id[RR_NET_TXN_ID_BYTES], uint32_t *group_id,
                         uint64_t *index);

void rr_net_commit_ok_encode(const rr_net_commit_ok_t *m, uint8_t *out);
rr_status_t rr_net_commit_ok_decode(const uint8_t *body, size_t len, rr_net_commit_ok_t *out);

void rr_net_rollback_ok_encode(uint32_t request_id, uint8_t *out);
rr_status_t rr_net_rollback_ok_decode(const uint8_t *body, size_t len, uint32_t *request_id);

/* out has RR_NET_PUBLISH_FIXED bytes. */
void rr_net_publish_head_encode(const rr_net_publish_t *m, uint8_t *out);

/* Appends one message at out. RR_ERR_INVALID for a bad topic name or a record that does not fit. */
rr_status_t rr_net_publish_msg_encode(const char *topic, const rr_record_t *rec, uint8_t *out,
                                      size_t cap, size_t *len);

/*
 * Reads the fixed part. RR_ERR_CORRUPT for a short body, a reserved byte that is not zero, a mode
 * or ack value that is not defined, or a count of 0 or above RR_NET_PUBLISH_COUNT_MAX.
 */
rr_status_t rr_net_publish_decode(const uint8_t *body, size_t len, rr_net_publish_t *out,
                                  rr_net_publish_iter_t *it);

/* Call count times. RR_ERR_CORRUPT for a bad name length or a record that is not whole. */
rr_status_t rr_net_publish_next(rr_net_publish_iter_t *it, rr_net_publish_msg_t *m);

/* RR_ERR_CORRUPT unless every message was read and no bytes remain. */
rr_status_t rr_net_publish_finish(const rr_net_publish_iter_t *it);

/* statuses has count bytes. out has RR_NET_PUBLISH_OK_FIXED + count bytes. */
void rr_net_publish_ok_encode(uint32_t request_id, const uint8_t *statuses, uint16_t count,
                              uint8_t *out, size_t *len);

/* statuses has RR_NET_PUBLISH_COUNT_MAX bytes. */
rr_status_t rr_net_publish_ok_decode(const uint8_t *body, size_t len, uint32_t *request_id,
                                     uint8_t *statuses, uint16_t *count);

typedef struct rr_net_subscribe {
	uint32_t request_id;
	uint8_t form;  /* RR_NET_SUB_* */
	uint8_t start; /* RR_NET_START_* */
	uint32_t batch_max_messages;
	uint32_t batch_max_bytes;
	char name[RR_NET_SUB_NAME_BYTES + 1];
	char topic[RR_NET_TOPIC_NAME_BYTES + 1];
	uint16_t flags; /* reserved for a join: zero. The extension bytes are empty too */
} rr_net_subscribe_t;

typedef struct rr_net_subscribe_ok {
	uint32_t request_id;
	uint32_t subscription_id;
	/* Changes on a SEEK or a takeover */
	uint32_t generation;
	uint64_t cursor;
	uint32_t batch_max_messages;
	uint32_t batch_max_bytes;
	uint16_t flags; /* the shape the server opened: zero until a join exists */
} rr_net_subscribe_ok_t;

typedef struct rr_net_ack {
	uint32_t request_id;
	uint32_t subscription_id;
	uint32_t generation;
	uint64_t sequence;
} rr_net_ack_t;

typedef struct rr_net_seek {
	uint32_t request_id;
	uint32_t subscription_id;
	uint8_t kind;   /* RR_NET_SEEK_* */
	uint64_t value; /* a sequence, or a commit time in microseconds for TIME */
} rr_net_seek_t;

typedef struct rr_net_seek_ok {
	uint32_t request_id;
	uint32_t generation;
	uint64_t cursor;
} rr_net_seek_ok_t;

/* The fixed part of MESSAGE. The record follows it. */
typedef struct rr_net_message {
	uint32_t subscription_id;
	uint32_t generation;
	uint8_t flags; /* RR_NET_DELIVER_* */
	uint16_t delivery_count;
	uint64_t sequence;
	uint64_t commit_time_us;
	rr_record_t rec;
	const uint8_t *record_bytes;
	size_t record_len;
} rr_net_message_t;

/* The fixed part of BATCH. The entries follow it. */
typedef struct rr_net_batch {
	uint32_t subscription_id;
	uint32_t generation;
	uint8_t flags;
	uint16_t delivery_count;
	uint64_t first_sequence;
	uint32_t count;
} rr_net_batch_t;

typedef struct rr_net_batch_entry {
	uint64_t sequence;
	uint64_t commit_time_us;
	uint8_t flags;
	rr_record_t rec;
	const uint8_t *record_bytes;
	size_t record_len;
} rr_net_batch_entry_t;

typedef struct rr_net_batch_iter {
	const uint8_t *in;
	size_t len;
	size_t pos;
	uint32_t left;
} rr_net_batch_iter_t;

/* out has FIXED + 2 * RR_NET_TOPIC_NAME_BYTES bytes. RR_ERR_INVALID for a name that is too long. */
rr_status_t rr_net_subscribe_encode(const rr_net_subscribe_t *m, uint8_t *out, size_t *len);

/*
 * RR_ERR_CORRUPT for a wrong length, a form or start that is not defined, an empty name, or flags
 * or an extension length that is not zero (reserved). Names are unchecked. The encoder returns
 * RR_ERR_INVALID for non-zero flags.
 */
rr_status_t rr_net_subscribe_decode(const uint8_t *body, size_t len, rr_net_subscribe_t *out);

/* The decoder returns RR_ERR_CORRUPT for flags or a reserved field that is not zero. */
void rr_net_subscribe_ok_encode(const rr_net_subscribe_ok_t *m, uint8_t *out);
rr_status_t rr_net_subscribe_ok_decode(const uint8_t *body, size_t len, rr_net_subscribe_ok_t *out);

void rr_net_ack_encode(const rr_net_ack_t *m, uint8_t *out);
rr_status_t rr_net_ack_decode(const uint8_t *body, size_t len, rr_net_ack_t *out);

void rr_net_seek_encode(const rr_net_seek_t *m, uint8_t *out);

/*
 * RR_ERR_CORRUPT for a wrong length, an undefined kind or a reserved field that is not zero. The
 * value must be 0 for EARLIEST and LATEST.
 */
rr_status_t rr_net_seek_decode(const uint8_t *body, size_t len, rr_net_seek_t *out);

void rr_net_seek_ok_encode(const rr_net_seek_ok_t *m, uint8_t *out);
rr_status_t rr_net_seek_ok_decode(const uint8_t *body, size_t len, rr_net_seek_ok_t *out);

/* out has RR_NET_MESSAGE_FIXED bytes. The caller appends the encoded record. */
void rr_net_message_head_encode(const rr_net_message_t *m, uint8_t *out);

/* RR_ERR_CORRUPT for a bad fixed part, a record that is not whole or has a delta, or extra bytes.
 */
rr_status_t rr_net_message_decode(const uint8_t *body, size_t len, rr_net_message_t *out);

/* out has RR_NET_BATCH_FIXED bytes. */
void rr_net_batch_head_encode(const rr_net_batch_t *m, uint8_t *out);

/* out has RR_NET_BATCH_ENTRY_FIXED bytes. The caller appends the encoded record. */
void rr_net_batch_entry_head_encode(const rr_net_batch_entry_t *m, uint8_t *out);

/* RR_ERR_CORRUPT for a short body, a reserved field that is not zero, or a count of 0 or too big.
 */
rr_status_t rr_net_batch_decode(const uint8_t *body, size_t len, rr_net_batch_t *out,
                                rr_net_batch_iter_t *it);

/* Call count times. RR_ERR_CORRUPT for a record that is not whole or has a delta. */
rr_status_t rr_net_batch_next(rr_net_batch_iter_t *it, rr_net_batch_entry_t *e);

/* RR_ERR_CORRUPT unless every entry was read and no bytes remain. */
rr_status_t rr_net_batch_finish(const rr_net_batch_iter_t *it);

/* PING and PONG carry a token. out has RR_NET_PING_BYTES. RR_ERR_CORRUPT for any other length. */
void rr_net_ping_encode(uint64_t token, uint8_t *out);
rr_status_t rr_net_ping_decode(const uint8_t *body, size_t len, uint64_t *token);

/* out has RR_NET_FRAME_HEADER_BYTES + len bytes. Returns the frame length. */
size_t rr_net_client_frame_build(uint8_t *out, uint8_t type, const uint8_t *body, size_t len);

#endif
