/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_HOOKS_H
#define RR_HOOKS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/abi/rr_ext.h"
#include "ratchet/abi/rr_ext_hooks.h"
#include "ratchet/core/status.h"

/*
 * The server side of the hooks: any module calls these where the event happens. Each one returns at
 * once when no extension registered the hook. The hook list is fixed while the server runs:
 * rr_ext_load sets it before other threads start and rr_ext_unload clears it after they stop.
 * rr_ext_add may append an extension while threads run: a slot is published only when it is whole,
 * and no slot is ever removed or moved. Any thread may call.
 */

/* True when at least one extension registered hooks. A caller may skip building an event. */
bool rr_hooks_active(void);

/*
 * The role of this node. The Raft thread calls it when the role changes. A hook that an extension
 * registered as a leader hook runs only while this is true. Any thread may read it. It starts
 * false.
 */
void rr_hooks_set_leader(bool leader);

/* Sets ev->start_us. Returns RR_EXT_REJECT when a hook rejected. */
int rr_hooks_before_accept(rr_ext_accept_event_t *ev);

/* result is one of RR_EXT_ACCEPT_*. The end time is taken here. */
void rr_hooks_after_accept(const rr_ext_accept_event_t *ev, int result);

/* The caller sets start_us. The end time is taken here. */
void rr_hooks_on_disconnect(rr_ext_disconnect_event_t *ev);

/* The hooks of the transaction path run on the Raft thread of the leader. */

/*
 * The hooks that belong to one topic take topic_mask: the OR of rr_hooks_ext_bit for each extension
 * enabled on the topic, or RR_EXT_MASK_ALL to skip the scope check. A topic-scoped extension runs
 * only when its bit is in the mask.
 */
#define RR_EXT_MASK_ALL UINT32_MAX

/*
 * The bit of the loaded extension with this name, 0 when none is loaded. It is node-local: the
 * order of the extensions in the load list sets it. Call from the Raft thread.
 */
uint32_t rr_hooks_ext_bit(const char *name);

/* True when a loaded extension is topic-scoped, so a caller must build a topic mask. */
bool rr_hooks_has_scoped(void);

/*
 * True when an extension of this name is loaded. *apply_hooks is set when it has a hook that runs
 * on a topic change (after_apply, roll, detach, drop or alter).
 */
bool rr_hooks_ext_loaded(const char *name, bool *apply_hooks);

/*
 * Fill names with the loaded extension names, at most max, and return the count. The pointers stay
 * valid while the process runs: a slot never moves and an extension is never removed.
 */
size_t rr_hooks_ext_names(const char **names, size_t max);

typedef struct rr_ext_command_info {
	uint32_t scope;  /* RR_EXT_CMD_TOPIC or RR_EXT_CMD_GLOBAL */
	uint32_t action; /* RR_EXT_ACTION_* */
} rr_ext_command_info_t;

/* RR_ERR_NOT_FOUND when no loaded extension of this name has the op. */
rr_status_t rr_hooks_command_find(const char *ext, const char *op, rr_ext_command_info_t *info);

typedef struct rr_ext_command_result {
	int code; /* 0 for success, else the code of the handler */
	size_t reply_len;
	char text[RR_EXT_VERDICT_TEXT_MAX]; /* a verdict text with control characters blanked */
} rr_ext_command_result_t;

/*
 * Call an op. reply has room for reply_cap bytes. The caller has checked the right of the
 * principal. RR_ERR_NOT_FOUND for an unknown extension or op, RR_ERR_INVALID for a body above
 * RR_EXT_CMD_BODY_MAX, a topic that does not fit the scope of the op (TOPIC needs one, GLOBAL needs
 * an empty one), or a handler that sets a reply longer than reply_cap. Else RR_OK, and the outcome
 * of the handler is in result.
 */
rr_status_t rr_hooks_command_call(const char *ext, const char *op, const char *topic,
                                  const char *principal, const uint8_t *body, size_t body_len,
                                  uint8_t *reply, size_t reply_cap,
                                  rr_ext_command_result_t *result);

/*
 * What a handler may call back into the server. propose runs the host side of propose_blob for
 * the topic of the command: it returns 0 or a RR_EXT_PROPOSE_* code. blob_get runs blob_get: *blob
 * is a buffer for rr_free. Both are called on the thread of the handler and may block.
 */
typedef struct rr_hooks_call {
	int (*propose)(void *ctx, const char *ext, const char *topic, uint32_t expected_version,
	               const uint8_t *blob, size_t len, uint32_t *new_version);
	int (*blob_get)(void *ctx, const char *ext, const char *topic, uint8_t **blob, size_t *len,
	                uint32_t *version);
	void *ctx;
} rr_hooks_call_t;

/* As rr_hooks_command_call. With call NULL, propose_blob returns RR_EXT_PROPOSE_INVALID. */
rr_status_t rr_hooks_command_run(const char *ext, const char *op, const char *topic,
                                 const char *principal, const uint8_t *body, size_t body_len,
                                 uint8_t *reply, size_t reply_cap, const rr_hooks_call_t *call,
                                 rr_ext_command_result_t *result);

/* Sets ev->start_us. Returns RR_EXT_REJECT when a hook rejected. */
int rr_hooks_before_publish(rr_ext_publish_event_t *ev, uint32_t topic_mask);

/*
 * Run the validate hooks of the extensions that apply to the topic, in load order. The first reject
 * stops the chain: it returns RR_EXT_REJECT and *verdict holds its code (at least 1), the clean
 * text and the extension name. Otherwise it returns RR_EXT_CONTINUE and verdict->payload_tag is the
 * tag of the last extension that set one (0 for none). ev->size is set by the caller. Thread safe.
 */
int rr_hooks_validate_publish(const rr_ext_validate_event_t *ev, uint32_t topic_mask,
                              rr_ext_verdict_t *verdict);

/* The end time is taken here. result is 0, RR_EXT_RESULT_CONFLICT or an error code. */
void rr_hooks_after_publish(const rr_ext_publish_event_t *ev, int result, uint32_t topic_mask);

/* Sets ev->start_us. Returns RR_EXT_REJECT when a hook rejected. */
int rr_hooks_before_commit(rr_ext_commit_event_t *ev);

/* The end time is taken here. result is 0 or an error code. */
void rr_hooks_after_commit(const rr_ext_commit_event_t *ev, int result);

/* Sets ev->start_us. */
void rr_hooks_on_txn_begin(rr_ext_txn_event_t *ev);

/* The caller sets start_us and reason. The end time is taken here. */
void rr_hooks_on_txn_abort(rr_ext_txn_event_t *ev);

/* Monotonic microseconds, for the start time of a storage event. 0 when the clock fails. */
uint64_t rr_hooks_now_us(void);

/* The storage hooks run after the work, on the thread that did it. The end time is taken here. */
void rr_hooks_after_flush(const rr_ext_flush_event_t *ev, int result);
void rr_hooks_after_apply(const rr_ext_apply_event_t *ev, int result);
void rr_hooks_after_checkpoint(const rr_ext_checkpoint_event_t *ev, int result);
void rr_hooks_after_compact(const rr_ext_compact_event_t *ev, int result);
void rr_hooks_after_roll(const rr_ext_roll_event_t *ev, int result, uint32_t topic_mask);
void rr_hooks_after_detach(const rr_ext_detach_event_t *ev, int result, uint32_t topic_mask);
void rr_hooks_after_drop(const rr_ext_drop_event_t *ev, int result, uint32_t topic_mask);
void rr_hooks_after_alter(const rr_ext_alter_event_t *ev, int result, uint32_t topic_mask);

/* A SAMPLE was served. The caller sets ev->size and ev->start_us. Client thread. */
void rr_hooks_after_sample(const rr_ext_sample_event_t *ev, int result, uint32_t topic_mask);

/*
 * Call on_topic_ext_changed of the one extension named ev->ext, if it is loaded and runs on this
 * node. The topic scope is not checked: a disabled extension is still told. Sets ev->size and
 * ev->start_us. Returns the code of the hook, 0 when it succeeded or when no hook ran.
 */
int rr_hooks_on_topic_ext_changed(rr_ext_topic_change_event_t *ev);

/*
 * A replicated file changed on this node. First the host keeps its copy of the file for the
 * extension (see file_pin_global), then it calls on_file_changed of the one extension named
 * ev->ext, if it is loaded and runs on this node. Sets ev->size and ev->start_us. Returns the code
 * of the hook, 0 when it succeeded or when no hook ran.
 */
int rr_hooks_on_file_changed(rr_ext_file_change_event_t *ev);

/*
 * What the host calls file_write_global, file_remove_global and file_load_global reach in the
 * server. write proposes the change on the leader and waits for the commit: remove is true for a
 * remove (data is NULL). It returns 0 or a RR_EXT_FILE_* code, and sets *new_version. load reads
 * the local copy: *data is a buffer for rr_free. Both run on the thread of the caller and may
 * block. ctx is passed back. Set once by the server, NULL clears it: then every call returns
 * RR_EXT_FILE_INVALID.
 */
typedef struct rr_hooks_file_ops {
	int (*write)(void *ctx, const char *ext, const char *name, uint32_t expected_version,
	             const uint8_t *data, size_t len, bool remove, uint32_t *new_version);
	int (*load)(void *ctx, const char *ext, const char *name, uint8_t **data, size_t *len,
	            uint32_t *version);
	void *ctx;
} rr_hooks_file_ops_t;

void rr_hooks_set_file_ops(const rr_hooks_file_ops_t *ops);

/*
 * The global file quota of an extension: the sum of its settings with RR_EXT_SETTING_DISK_GLOBAL.
 * Returns false when the extension is not loaded. *bytes is 0 when it has none.
 */
bool rr_hooks_ext_global_quota(const char *name, uint64_t *bytes);

/* The first 8 bytes of SHA-256 over the principal, little-endian. 0 when it cannot be made. */
uint64_t rr_hooks_principal_hash(const char *principal);

#endif
