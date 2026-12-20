/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_EXT_HOOKS_H
#define RR_EXT_HOOKS_H

/*
 * Hooks of the extension API. Included by rr_ext.h: an extension includes only that header.
 *
 * A hook runs inline on the server thread where the event happens. It must be thread safe, must not
 * block for long, and must not call back into the server. The server cannot bound its cost.
 * before_<action> gets a mutable event and returns RR_EXT_CONTINUE or RR_EXT_REJECT. A field of an
 * event changes the server only where its comment says so. after_<action> gets a const event.
 * on_<event> reports a point in time with no start and end. A pointer in an event is valid only
 * during the call. No event holds payload
 * bytes, key bytes or header values, except the validate event.
 * Several extensions: before hooks run in load order and the first reject stops the chain. After
 * and on hooks run for every extension. Each table is copied at registration.
 */

#include <stddef.h>
#include <stdint.h>

#define RR_EXT_CONTINUE 0
#define RR_EXT_REJECT 1

/*
 * The role of this node in the group of an event (group_role): a request hook sees the group that
 * took the request, the transaction's group inside a transaction; a log or storage hook sees the
 * group whose log carries the entry. Every hook runs wherever its event happens, on every role: an
 * extension that acts on one role tests these bits. One bit is set, none when the event has no
 * group.
 */
#define RR_EXT_ROLE_LEADER 1u   /* this node leads the group */
#define RR_EXT_ROLE_FOLLOWER 2u /* a voting member that does not lead */
#define RR_EXT_ROLE_LEARNER 4u  /* a member that does not vote */

/* The result that after_accept sees. */
#define RR_EXT_ACCEPT_OK 0       /* the connection is served */
#define RR_EXT_ACCEPT_REJECTED 1 /* a before_accept hook rejected it */
#define RR_EXT_ACCEPT_AT_LIMIT 2 /* the node is at max_connections */
#define RR_EXT_ACCEPT_FAILED 3   /* the node could not start a thread for it */

/*
 * A client connection after its TLS handshake and before its session starts. No field changes the
 * server. A reject closes the connection with an ERROR frame (DENIED).
 */
typedef struct rr_ext_accept_event {
	uint32_t size;            /* bytes in this struct */
	uint32_t connections;     /* client connections in use, not counting this one */
	uint32_t max_connections; /* the limit of client connections */
	uint32_t reserved;
	uint64_t session_id;     /* 0 until the connection is accepted */
	uint64_t principal_hash; /* first 8 bytes of SHA-256 of the principal, little-endian */
	const char *principal;   /* SPIFFE ID of the client certificate */
	uint64_t start_us;       /* monotonic microseconds, set by the server before before_accept */
} rr_ext_accept_event_t;

/* A client connection that was accepted has ended. */
typedef struct rr_ext_disconnect_event {
	uint32_t size;        /* bytes in this struct */
	uint32_t established; /* 1 when the session started, 0 when the hello exchange failed */
	uint64_t session_id;
	uint64_t principal_hash;
	const char *principal;
	uint64_t start_us; /* when the connection was accepted */
	uint64_t end_us;   /* when it ended */
} rr_ext_disconnect_event_t;

/* The result that an after hook sees: 0 for success, or the error code sent to the client. */
#define RR_EXT_RESULT_CONFLICT (-1) /* a publish whose message id was repeated: a soft failure */
#define RR_EXT_RESULT_UNKNOWN (-2)  /* outcome not known here: the client got no answer */

/* The kinds of a commit entry. */
#define RR_EXT_COMMIT_TXN 1     /* COMMIT of an open transaction */
#define RR_EXT_COMMIT_ALONE 2   /* a publish with no transaction: one message */
#define RR_EXT_COMMIT_PREPARE 3 /* PREPARE of an open transaction */

/* Why an open transaction ended with no commit. */
#define RR_EXT_ABORT_ROLLBACK 1   /* the client sent ROLLBACK */
#define RR_EXT_ABORT_ERROR 2      /* a request in the transaction failed */
#define RR_EXT_ABORT_TIMEOUT 3    /* the transaction timeout passed */
#define RR_EXT_ABORT_LEADER 4     /* this node is not the leader any more */
#define RR_EXT_ABORT_DISCONNECT 5 /* the client went away */

/*
 * One message of a PUBLISH, on the leader. before_publish runs before any check, so topic_id is 0
 * there. No field changes the server: a reject answers DENIED and ends an open transaction.
 * after_publish sees the topic id and the result (RR_EXT_RESULT_CONFLICT is a soft failure).
 */
typedef struct rr_ext_publish_event {
	uint32_t size;
	uint32_t in_txn;   /* 1 in an open transaction, 0 for a publish with no transaction */
	uint32_t topic_id; /* 0 until the topic is known */
	uint32_t key_bytes;
	uint32_t value_bytes;
	uint32_t reserved;
	uint64_t session_id;
	uint64_t principal_hash;
	const char *principal;
	const char *topic;   /* the topic name as sent */
	uint64_t start_us;   /* monotonic, set by the server before before_publish */
	uint32_t group_id;   /* 0 when the event has no group */
	uint32_t group_role; /* RR_EXT_ROLE_* of this node in that group */
} rr_ext_publish_event_t;

/*
 * A commit entry, on the leader, just before it is proposed. A reject answers DENIED and drops the
 * open transaction. after_commit runs when the entry is applied (the client gets its answer), or
 * when the commit fails. Its log_index is 0 when the entry was never proposed.
 */
typedef struct rr_ext_commit_event {
	uint32_t size;
	uint32_t kind;     /* RR_EXT_COMMIT_* */
	uint32_t messages; /* messages in the entry */
	uint32_t bytes;    /* bytes of the encoded messages */
	uint64_t session_id;
	uint64_t principal_hash;
	const char *principal;
	uint64_t start_us;
	uint64_t log_index;
	uint32_t group_id;   /* 0 when the event has no group */
	uint32_t group_role; /* RR_EXT_ROLE_* of this node in that group */
} rr_ext_commit_event_t;

/*
 * An open transaction began (on_txn_begin) or ended with no commit (on_txn_abort). An abort after
 * this node lost the lead (RR_EXT_ABORT_LEADER) still reports LEADER: the role that held it.
 */
typedef struct rr_ext_txn_event {
	uint32_t size;
	uint32_t reason;   /* RR_EXT_ABORT_*, 0 at begin */
	uint32_t messages; /* staged when it ended, 0 at begin */
	uint32_t bytes;
	uint64_t session_id;
	uint64_t principal_hash;
	uint64_t start_us;   /* when it began */
	uint64_t end_us;     /* 0 at begin */
	uint32_t group_id;   /* 0 when the event has no group */
	uint32_t group_role; /* RR_EXT_ROLE_* of this node in that group */
} rr_ext_txn_event_t;

/*
 * Storage events. They are read-only and come after the work: they run on the thread that did it
 * (the flusher thread, the Raft thread, a data group's store thread or the flusher thread for a
 * compaction; or, at a stop that could not drain, the stopping thread), so they must be quick.
 * result is 0, or 1 when the work failed. A replicated path has no before hook, because a node must
 * write the same bytes as every other node.
 */

/* The kinds of a log entry, as seen by after_apply. They match the log format. */
#define RR_EXT_ENTRY_NOOP 1
#define RR_EXT_ENTRY_CONFIG 2
#define RR_EXT_ENTRY_PREPARE 3
#define RR_EXT_ENTRY_COMMIT 4
#define RR_EXT_ENTRY_ABORT 5
#define RR_EXT_ENTRY_TOPIC_CREATE 6
#define RR_EXT_ENTRY_ACL 7
#define RR_EXT_ENTRY_CURSOR 8
#define RR_EXT_ENTRY_LEASE 9
#define RR_EXT_ENTRY_DETACH 10
#define RR_EXT_ENTRY_TOPIC_DROP 11
#define RR_EXT_ENTRY_TOPIC_ALTER 12
#define RR_EXT_ENTRY_TOPIC_EXT 13
#define RR_EXT_ENTRY_EXT_FILE 14
#define RR_EXT_ENTRY_TOPIC_ATTACH 16
#define RR_EXT_ENTRY_TOPIC_DETACH 17

/* A batch of the flusher that made entries durable: one fsync for all of them. */
typedef struct rr_ext_flush_event {
	uint32_t size;
	uint32_t requests;       /* requests in the batch, reads and truncations included */
	uint32_t appended;       /* entries written, or truncations done, before the fsync */
	uint32_t reads;          /* log reads in the batch */
	uint64_t appended_bytes; /* payload bytes of the appended entries */
	uint64_t synced_index;   /* the last durable log index after the fsync */
	uint64_t sync_us;        /* how long the fsync took */
	uint64_t start_us;       /* when the batch was taken */
	uint32_t group_id;       /* 0 when the event has no group */
	uint32_t group_role;     /* RR_EXT_ROLE_* of this node in that group */
} rr_ext_flush_event_t;

/*
 * One log entry that the apply step applied. In a data group the event comes on the group's store
 * thread, once the messages of the entry are written to the segment files: after the client has
 * its answer. Or, at a stop that could not drain, on the stopping thread, with result 1 for an
 * entry that is not written. A replay after a restart applies entries too, on the thread that
 * starts the node.
 */
typedef struct rr_ext_apply_event {
	uint32_t size;
	uint32_t kind;          /* RR_EXT_ENTRY_* */
	uint32_t messages;      /* messages written by a COMMIT of a transaction, else 0 */
	uint32_t payload_bytes; /* bytes of the entry payload */
	uint64_t index;         /* log index */
	uint64_t term;
	uint64_t start_us;
	uint32_t group_id;   /* 0 when the event has no group */
	uint32_t group_role; /* RR_EXT_ROLE_* of this node in that group */
} rr_ext_apply_event_t;

/* The checkpoint (meta.mta) was saved, or the save failed. */
typedef struct rr_ext_checkpoint_event {
	uint32_t size;
	uint32_t reserved;
	uint64_t applied_index; /* the log index that the checkpoint covers */
	uint64_t start_us;
	uint32_t group_id;   /* 0 when the event has no group */
	uint32_t group_role; /* RR_EXT_ROLE_* of this node in that group */
} rr_ext_checkpoint_event_t;

/* The old log files were deleted, or the compaction failed. */
typedef struct rr_ext_compact_event {
	uint32_t size;
	uint32_t pinned; /* 1 when a slow node held the floor back */
	uint64_t floor_index;
	uint64_t log_bytes;  /* bytes of the log on disk after the compaction */
	uint64_t start_us;   /* when the compaction was queued */
	uint32_t group_id;   /* 0 when the event has no group */
	uint32_t group_role; /* RR_EXT_ROLE_* of this node in that group */
} rr_ext_compact_event_t;

/*
 * A partition started a new segment file. The old file is complete and synced. The hook runs on
 * the thread that rolled: the partition's writer thread when the group has writers, else the
 * group's store thread. It is called for the extensions of the topic as of the entry whose messages
 * rolled, and with writers it can come after the hooks of later entries (an alter, an extension
 * change): an extension that is disabled on a topic can still get a roll of an earlier entry.
 */
typedef struct rr_ext_roll_event {
	uint32_t size;
	uint32_t topic_id;
	uint32_t partition;
	uint32_t reserved;
	uint64_t base_offset;  /* the first offset of the new file */
	uint64_t closed_bytes; /* the size of the file that was closed */
	uint64_t start_us;
	uint32_t group_id;   /* 0 when the event has no group */
	uint32_t group_role; /* RR_EXT_ROLE_* of this node in that group */
} rr_ext_roll_event_t;

/*
 * Retention deleted old segment files of a partition, or failed to. Runs on every node, once the
 * node's writers wrote past the retention entry: later entries may be applied before it.
 */
typedef struct rr_ext_detach_event {
	uint32_t size;
	uint32_t topic_id;
	uint32_t partition;
	uint32_t files; /* files deleted */
	uint64_t floor_offset;
	uint64_t bytes; /* the size of the files deleted */
	uint64_t start_us;
	uint32_t group_id;   /* 0 when the event has no group */
	uint32_t group_role; /* RR_EXT_ROLE_* of this node in that group */
} rr_ext_detach_event_t;

/*
 * A topic was dropped and its files are deleted. Runs on every node, after the first checkpoint
 * past the drop, so later entries may be applied first. A crash between that checkpoint and the
 * delete leaves the rest to the next start, which deletes it without this event.
 */
typedef struct rr_ext_drop_event {
	uint32_t size;
	uint32_t topic_id;
	uint32_t partitions;
	uint32_t files; /* files deleted */
	uint64_t bytes; /* the size of the files deleted */
	uint64_t start_us;
	uint32_t group_id;   /* 0 when the event has no group */
	uint32_t group_role; /* RR_EXT_ROLE_* of this node in that group */
} rr_ext_drop_event_t;

/*
 * The settings of a topic changed. Runs on every node when it applies the entry. changed has bit 0
 * for retention, bit 1 for the largest message and bit 2 for the segment size. A retention of 0
 * keeps for ever.
 */
typedef struct rr_ext_alter_event {
	uint32_t size;
	uint32_t topic_id;
	uint32_t settings_version; /* the version after the change */
	uint32_t changed;
	uint64_t old_retention_ms;
	uint64_t new_retention_ms;
	uint32_t old_max_message_bytes;
	uint32_t new_max_message_bytes;
	uint64_t old_segment_bytes;
	uint64_t new_segment_bytes;
	uint64_t start_us;
	uint32_t group_id;   /* 0 when the event has no group */
	uint32_t group_role; /* RR_EXT_ROLE_* of this node in that group */
} rr_ext_alter_event_t;

/*
 * A client sampled a topic with SAMPLE. Runs on the node that served it, after the read. result is
 * 0 when a message was read or the topic has none, else the status of the failed read. sequence is
 * 0 when no message was read. principal is the caller and is valid during the call. It holds no
 * key, header or value.
 */
typedef struct rr_ext_sample_event {
	uint32_t size;
	uint32_t topic_id;
	uint64_t sequence;
	uint32_t value_size;
	uint32_t reserved;
	const char *principal;
	uint64_t start_us;
	uint32_t group_id;   /* 0 when the event has no group */
	uint32_t group_role; /* RR_EXT_ROLE_* of this node in that group */
} rr_ext_sample_event_t;

/*
 * One extension of one topic changed: it was enabled, disabled, or got a new blob or flags. Runs on
 * every node when it applies the entry, after the topic state changed, and only for the extension
 * named in ext. A topic that is created with extensions gives one event each, with old_version 0.
 * blob is set only when blob_changed is 1 and the new state is enabled; it is valid during the
 * call.
 */
typedef struct rr_ext_topic_change_event {
	uint32_t size;
	uint32_t topic_id;
	uint32_t old_version; /* ext_version before the change, 0 for a new topic */
	uint32_t new_version;
	uint32_t was_enabled;
	uint32_t now_enabled;
	uint32_t blob_changed;
	uint32_t blob_bytes;
	const uint8_t *blob; /* NULL when blob_bytes is 0 */
	const char *topic;
	const char *ext;
	uint64_t start_us;
	uint32_t group_id;   /* 0 when the event has no group */
	uint32_t group_role; /* RR_EXT_ROLE_* of this node in that group */
} rr_ext_topic_change_event_t;

/*
 * A replicated (global) file of this extension changed, on every node, after the apply step stored
 * it: also during the replay at a restart, for each entry that really changed a file. version is
 * the file version after the change: a write makes it the version of the data, a remove makes it
 * the version that the next write must pass as expected_version. removed is 1 for a remove. data
 * is the new content of a write and is valid only during the call: NULL when data_bytes is 0.
 * Only the extension named in ext is told. The hook runs on the Raft thread: it must be quick and
 * must not wait. A long rebuild goes to a thread of the host. To keep the content after the call,
 * use file_pin_global, which gives an immutable version that stays valid until it is unpinned.
 */
typedef struct rr_ext_file_change_event {
	uint32_t size;
	uint32_t version;
	uint32_t removed;
	uint32_t data_bytes;
	const uint8_t *data;
	const char *ext;
	const char *name;
	uint64_t start_us;
	uint32_t group_id;   /* 0 when the event has no group */
	uint32_t group_role; /* RR_EXT_ROLE_* of this node in that group */
} rr_ext_file_change_event_t;

/*
 * The live settings of one extension that a reload changed (RR_EXT_SETTING_LIVE). Values are the
 * text of rr.conf. The host stores the new values before the call, so get_u64 and get_string
 * already return them. An item with no old value shows an empty text. key and the values are valid
 * only during the call. The hook runs on the thread of the reload and must be quick.
 */
typedef struct rr_ext_setting_change_item {
	const char *key;
	const char *old_value;
	const char *new_value;
} rr_ext_setting_change_item_t;

typedef struct rr_ext_settings_change_event {
	uint32_t size;
	uint32_t count;
	const rr_ext_setting_change_item_t *items;
	const char *ext;
	uint64_t start_us;
} rr_ext_settings_change_event_t;

/*
 * The load check of one extension. The host calls the hook once, after every extension of the
 * load has run rr_ext_init and the settings are checked. reason has room for reason_cap bytes: the
 * extension writes a short text there when it returns a code other than 0. The text goes to the
 * log and never to a client, so it must not hold payload data or keys.
 */
#define RR_EXT_LOAD_REASON_MAX 256u

typedef struct rr_ext_load_check_event {
	uint32_t size;
	char *reason;
	size_t reason_cap;
	const char *ext;
} rr_ext_load_check_event_t;

/*
 * One message of a PUBLISH for validation, on the leader. This is the one event that holds payload
 * bytes: key and value are const and valid only during the call. The hook runs on client threads,
 * concurrently, so it must be thread safe. The text of a verdict must never hold payload values.
 */
typedef struct rr_ext_validate_event {
	uint32_t size;
	uint32_t in_txn;   /* 1 in an open transaction, 0 for a publish with no transaction */
	uint32_t topic_id; /* 0 until the topic is known */
	uint32_t key_bytes;
	uint32_t value_bytes;
	uint32_t reserved;
	const uint8_t *key;   /* NULL when key_bytes is 0 */
	const uint8_t *value; /* NULL when value_bytes is 0 */
	uint64_t session_id;
	uint64_t principal_hash;
	const char *principal;
	const char *topic;
	uint32_t group_id;   /* 0 when the event has no group */
	uint32_t group_role; /* RR_EXT_ROLE_* of this node in that group */
} rr_ext_validate_event_t;

#define RR_EXT_VERDICT_NAME_MAX 64u
#define RR_EXT_VERDICT_TEXT_BYTES 256u

/*
 * The answer of a validate hook. The hook sets payload_tag to accept a message with a tag (0 means
 * no tag), or code above 0 and a text of at most 255 bytes to reject it. The host blanks control
 * characters in the text and fills ext with the name of the rejecting extension.
 */
typedef struct rr_ext_verdict {
	uint32_t code;
	uint32_t payload_tag;
	char ext[RR_EXT_VERDICT_NAME_MAX];
	char text[RR_EXT_VERDICT_TEXT_BYTES];
} rr_ext_verdict_t;

typedef int (*rr_ext_before_accept_fn)(void *ext_ctx, rr_ext_accept_event_t *ev);
typedef void (*rr_ext_after_accept_fn)(void *ext_ctx, const rr_ext_accept_event_t *ev, int result,
                                       uint64_t end_us);
typedef void (*rr_ext_on_disconnect_fn)(void *ext_ctx, const rr_ext_disconnect_event_t *ev);

typedef int (*rr_ext_before_publish_fn)(void *ext_ctx, rr_ext_publish_event_t *ev);
typedef void (*rr_ext_after_publish_fn)(void *ext_ctx, const rr_ext_publish_event_t *ev, int result,
                                        uint64_t end_us);
typedef int (*rr_ext_validate_publish_fn)(void *ext_ctx, const rr_ext_validate_event_t *ev,
                                          rr_ext_verdict_t *verdict);
typedef int (*rr_ext_before_commit_fn)(void *ext_ctx, rr_ext_commit_event_t *ev);
typedef void (*rr_ext_after_commit_fn)(void *ext_ctx, const rr_ext_commit_event_t *ev, int result,
                                       uint64_t end_us);
typedef void (*rr_ext_on_txn_fn)(void *ext_ctx, const rr_ext_txn_event_t *ev);
typedef void (*rr_ext_after_flush_fn)(void *ext_ctx, const rr_ext_flush_event_t *ev, int result,
                                      uint64_t end_us);
typedef void (*rr_ext_after_apply_fn)(void *ext_ctx, const rr_ext_apply_event_t *ev, int result,
                                      uint64_t end_us);
typedef void (*rr_ext_after_checkpoint_fn)(void *ext_ctx, const rr_ext_checkpoint_event_t *ev,
                                           int result, uint64_t end_us);
typedef void (*rr_ext_after_compact_fn)(void *ext_ctx, const rr_ext_compact_event_t *ev, int result,
                                        uint64_t end_us);
typedef void (*rr_ext_after_roll_fn)(void *ext_ctx, const rr_ext_roll_event_t *ev, int result,
                                     uint64_t end_us);
typedef void (*rr_ext_after_detach_fn)(void *ext_ctx, const rr_ext_detach_event_t *ev, int result,
                                       uint64_t end_us);
typedef void (*rr_ext_after_drop_fn)(void *ext_ctx, const rr_ext_drop_event_t *ev, int result,
                                     uint64_t end_us);
typedef void (*rr_ext_after_alter_fn)(void *ext_ctx, const rr_ext_alter_event_t *ev, int result,
                                      uint64_t end_us);
typedef void (*rr_ext_after_sample_fn)(void *ext_ctx, const rr_ext_sample_event_t *ev, int result,
                                       uint64_t end_us);

/*
 * Returns 0 when the extension has built its state for the change, or a non-zero code when it
 * could not. The host logs the code and the topic refuses publishes on this node until a later
 * call for the same extension and topic returns 0 (or the extension is disabled on the topic). The
 * apply itself never fails because of the result.
 */
typedef int (*rr_ext_on_topic_ext_changed_fn)(void *ext_ctx, const rr_ext_topic_change_event_t *ev);

/*
 * Returns 0 when the extension took the change, or a non-zero code. The host logs a code and goes
 * on: the file stays as it is, the apply never fails because of the result.
 */
typedef int (*rr_ext_on_file_changed_fn)(void *ext_ctx, const rr_ext_file_change_event_t *ev);

/*
 * Returns 0 when the extension took the new values, or a non-zero code when it cannot honor them.
 * The host then logs the code, puts the old values back and reports the change as not applied.
 */
typedef int (*rr_ext_on_settings_changed_fn)(void *ext_ctx,
                                             const rr_ext_settings_change_event_t *ev);

/*
 * Returns 0 when the extension can run with the extensions and settings that are loaded, or a
 * non-zero code with a reason text. The host logs the code and the text and unloads the extension.
 * At startup a failure stops the server. The hook may call ext_loaded and read its settings.
 */
typedef int (*rr_ext_on_load_check_fn)(void *ext_ctx, const rr_ext_load_check_event_t *ev);

/*
 * Flags of rr_ext_hooks_t. TOPIC_SCOPED: the extension has the scope "topic". Its hooks that belong
 * to one topic (publish, roll, detach, drop, alter) run only for the topics that enabled it. A hook
 * with no topic (connection, transaction, flush, apply, checkpoint, compact) always runs. Without
 * the flag the scope is "node" and every hook runs for every topic.
 */
#define RR_EXT_HOOKS_TOPIC_SCOPED 1u

/*
 * The hooks of one extension. Set size to sizeof of this struct as the extension was built: a
 * server that knows fewer fields ignores the rest, and one that knows more sees NULL. A NULL entry
 * means the extension does not use that hook. New fields go at the end.
 */
typedef struct rr_ext_hooks {
	uint32_t size;
	void *ctx; /* the first argument of every hook */

	rr_ext_before_accept_fn before_accept;
	rr_ext_after_accept_fn after_accept;
	rr_ext_on_disconnect_fn on_disconnect;
	rr_ext_before_publish_fn before_publish;
	rr_ext_after_publish_fn after_publish;
	rr_ext_before_commit_fn before_commit;
	rr_ext_after_commit_fn after_commit;
	rr_ext_on_txn_fn on_txn_begin;
	rr_ext_on_txn_fn on_txn_abort;
	rr_ext_after_flush_fn after_flush;
	rr_ext_after_apply_fn after_apply;
	rr_ext_after_checkpoint_fn after_checkpoint;
	rr_ext_after_compact_fn after_compact;
	rr_ext_after_roll_fn after_roll;
	rr_ext_after_detach_fn after_detach;
	rr_ext_after_drop_fn after_drop;
	rr_ext_after_alter_fn after_alter;
	uint32_t flags; /* RR_EXT_HOOKS_* */
	rr_ext_validate_publish_fn validate_publish;
	rr_ext_on_topic_ext_changed_fn on_topic_ext_changed;
	rr_ext_on_file_changed_fn on_file_changed;
	rr_ext_on_settings_changed_fn on_settings_changed;
	rr_ext_on_load_check_fn on_load_check;
	rr_ext_after_sample_fn after_sample;
} rr_ext_hooks_t;

#endif
