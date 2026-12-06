/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_SHUTDOWN_H
#define RR_SHUTDOWN_H

#include <stdint.h>

#include "ratchet/core/status.h"

/*
 * Progress of a shutdown, for the operator. The state is per process, not per server: one rrd runs
 * one server. Any thread may call these.
 */

/* Record the step that starts now and log it as a WARN. step must be a string literal. */
void rr_shutdown_step(const char *step);

/* The current step and the time it has run, or NULL when no shutdown has started. */
const char *rr_shutdown_current(uint64_t *elapsed_ms);

/* Start a thread that logs the current step as a WARN every interval_ms. Pair it with _stop. */
rr_status_t rr_shutdown_watch_start(uint64_t interval_ms);
void rr_shutdown_watch_stop(void);

#endif
