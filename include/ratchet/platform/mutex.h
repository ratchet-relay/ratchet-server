/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_MUTEX_H
#define RR_MUTEX_H

#include <pthread.h>

#include "ratchet/core/status.h"

/* A mutex, not recursive. The caller owns the struct. Unlock it before destroy. */
typedef struct rr_mutex {
	pthread_mutex_t m;
} rr_mutex_t;

rr_status_t rr_mutex_init(rr_mutex_t *m);
void rr_mutex_destroy(rr_mutex_t *m);
rr_status_t rr_mutex_lock(rr_mutex_t *m);
rr_status_t rr_mutex_unlock(rr_mutex_t *m);

#endif
