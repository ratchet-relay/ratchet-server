#ifndef RR_HOOKS_H
#define RR_HOOKS_H

#include <stdbool.h>
#include <stdint.h>

#include "abi/rr_ext_hooks.h"

/*
 * The server side of the hooks: any module calls these where the event happens. Each one returns at
 * once when no extension registered the hook. The hook list is fixed while the server runs:
 * rr_ext_load sets it before other threads start and rr_ext_unload clears it after they stop. Any
 * thread may call.
 */

/* True when at least one extension registered hooks. A caller may skip building an event. */
bool rr_hooks_active(void);

/* Sets ev->start_us. Returns RR_EXT_REJECT when a hook rejected. */
int rr_hooks_before_accept(rr_ext_accept_event_t *ev);

/* result is one of RR_EXT_ACCEPT_*. The end time is taken here. */
void rr_hooks_after_accept(const rr_ext_accept_event_t *ev, int result);

/* The caller sets start_us. The end time is taken here. */
void rr_hooks_on_disconnect(rr_ext_disconnect_event_t *ev);

#endif
