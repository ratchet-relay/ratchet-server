/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_SIGNAL_H
#define RR_SIGNAL_H

#include "ratchet/core/status.h"
#include "ratchet/platform/thread.h"

typedef enum rr_signal_kind {
	RR_SIGNAL_STOP,  /* SIGINT or SIGTERM */
	RR_SIGNAL_RELOAD /* SIGHUP */
} rr_signal_kind_t;

/* Runs on the signal thread, in normal thread context: it may lock and log. */
typedef void (*rr_signal_fn_t)(rr_signal_kind_t kind, int signo, void *ctx);

typedef struct rr_signal {
	rr_thread_t thread;
	rr_signal_fn_t fn;
	void *ctx;
	int started;
} rr_signal_t;

/*
 * Block SIGINT, SIGTERM and SIGHUP in the calling thread and start one thread that waits for them
 * and calls fn. Call it first in main, before any other thread exists: new threads inherit the
 * block, so no thread takes the default action. A signal the process inherited as ignored is set
 * back to its default, so it reaches fn. Pair it with rr_signal_stop.
 */
rr_status_t rr_signal_start(rr_signal_t *s, rr_signal_fn_t fn, void *ctx);

/* Stop and join the signal thread. The signals stay blocked in the calling thread. */
void rr_signal_stop(rr_signal_t *s);

/* A fixed name such as "SIGTERM", or "signal" for a signal this module does not wait for. */
const char *rr_signal_name(int signo);

#endif
