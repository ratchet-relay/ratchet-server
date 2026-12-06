/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_THREAD_H
#define RR_THREAD_H

#include <pthread.h>

#include "ratchet/core/status.h"

/* A thread handle. The caller owns the struct. Join every thread that was created. */
typedef struct rr_thread {
	pthread_t handle;
} rr_thread_t;

typedef void *(*rr_thread_fn_t)(void *arg);

rr_status_t rr_thread_create(rr_thread_t *t, rr_thread_fn_t fn, void *arg);

/* *result gets the return value of fn. It may be NULL. */
rr_status_t rr_thread_join(rr_thread_t *t, void **result);

#endif
