/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_COND_H
#define RR_COND_H

#include <pthread.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/platform/mutex.h"

/* A condition variable. Callers hold the mutex and re-check their predicate after a wait. */
typedef struct rr_cond {
	pthread_cond_t c;
} rr_cond_t;

rr_status_t rr_cond_init(rr_cond_t *c);
void rr_cond_destroy(rr_cond_t *c);
rr_status_t rr_cond_wait(rr_cond_t *c, rr_mutex_t *m);

/* RR_ERR_TIMEOUT when the time passes. The wait uses the wall clock, so a clock step shifts it. */
rr_status_t rr_cond_timedwait(rr_cond_t *c, rr_mutex_t *m, uint64_t timeout_ms);
rr_status_t rr_cond_signal(rr_cond_t *c);
rr_status_t rr_cond_broadcast(rr_cond_t *c);

#endif
