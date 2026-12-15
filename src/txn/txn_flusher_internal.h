/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_TXN_FLUSHER_INTERNAL_H
#define RR_TXN_FLUSHER_INTERNAL_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/platform/cond.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/platform/thread.h"
#include "ratchet/txn/flusher.h"

/* Producers push on head. The flusher thread owns every other field except those marked. */
struct rr_flusher {
	_Atomic(rr_flush_req_t *) head;
	_Atomic bool sleeping;
	_Atomic bool stopping;
	rr_mutex_t mu;
	rr_cond_t cv;
	rr_thread_t thread;
	rr_txlog_t *log;
	rr_txlog_buf_t rbuf; /* the buffer of READ requests */
	uint32_t poll_ms;
	uint32_t group_id;
	uint64_t mark_interval_us; /* UINT64_MAX: no mark */
	uint64_t last_mark_us;     /* valid once marked is set */
	bool marked;
	bool full;            /* an append found the disk full and no append went through since */
	bool retry_now;       /* a compaction ran while appends wait */
	rr_flush_req_t *held; /* the append that found the disk full and waits */
	/* The lowest index given back since an append wrote there; 0: none. */
	uint64_t give_from;
	uint32_t full_retry_ms;
	uint64_t full_since_us; /* valid while full is set */
	uint64_t last_try_us;   /* valid while held is set */
	/* Written by the noting thread (release), read by the flusher (acquire). */
	_Atomic uint64_t committed;

	/* Written by the flusher after each sync. Waiters read synced under sync_mu. */
	_Atomic uint64_t synced;
	_Atomic bool failed;
	_Atomic bool held_now; /* appends wait for disk space */
	rr_mutex_t sync_mu;
	rr_cond_t sync_cv;
#ifdef RR_TEST_HOOKS
	_Atomic int test_fail_append; /* any thread: the status of the next APPEND, RR_OK for none */
#endif
};

void *rr_flusher_run(void *arg);

/* Run one READ_RANGE request on the flusher thread. */
rr_status_t rr_flusher_read_range_one(rr_flusher_t *f, rr_flush_req_t *req);

/* Wake the flusher if it sleeps. A failed wake only delays it: the flusher polls. */
void rr_flusher_wake(rr_flusher_t *f);

/* Publish the synced index, the failure and whether appends wait, then wake every waiter. */
void rr_flusher_publish(rr_flusher_t *f, uint64_t synced, bool failed, bool held);

#endif
