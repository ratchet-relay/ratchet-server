#ifndef RR_HOOKS_H
#define RR_HOOKS_H

#include <stdbool.h>
#include <stdint.h>

#include "abi/rr_ext_hooks.h"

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

/* Sets ev->start_us. Returns RR_EXT_REJECT when a hook rejected. */
int rr_hooks_before_publish(rr_ext_publish_event_t *ev);

/* The end time is taken here. result is 0, RR_EXT_RESULT_CONFLICT or an error code. */
void rr_hooks_after_publish(const rr_ext_publish_event_t *ev, int result);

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
void rr_hooks_after_roll(const rr_ext_roll_event_t *ev, int result);
void rr_hooks_after_detach(const rr_ext_detach_event_t *ev, int result);
void rr_hooks_after_drop(const rr_ext_drop_event_t *ev, int result);
void rr_hooks_after_alter(const rr_ext_alter_event_t *ev, int result);

/* The first 8 bytes of SHA-256 over the principal, little-endian. 0 when it cannot be made. */
uint64_t rr_hooks_principal_hash(const char *principal);

#endif
