/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "txn_flusher_internal.h"

rr_status_t rr_flusher_start(const rr_flusher_config_t *cfg, rr_flusher_t **out)
{
	if (cfg->log == NULL) {
		return RR_ERR_INVALID;
	}

	rr_flusher_t *f = RR_NEW(RR_MEM_TXN, rr_flusher_t);

	if (f == NULL) {
		return RR_ERR_NOMEM;
	}

	atomic_init(&f->head, NULL);
	atomic_init(&f->sleeping, false);
	atomic_init(&f->stopping, false);
	atomic_init(&f->synced, rr_txlog_synced_index(cfg->log));
	atomic_init(&f->failed, false);
	atomic_init(&f->held_now, false);
	atomic_init(&f->committed, 0);
#ifdef RR_TEST_HOOKS
	atomic_init(&f->test_fail_append, (int) RR_OK);
#endif
	f->log = cfg->log;
	f->group_id = cfg->group_id;
	f->poll_ms = cfg->idle_poll_ms != 0 ? cfg->idle_poll_ms : RR_FLUSHER_POLL_MS_DEFAULT;
	f->full_retry_ms =
	    cfg->full_retry_ms != 0 ? cfg->full_retry_ms : RR_FLUSHER_FULL_RETRY_MS_DEFAULT;
	f->held_tail = &f->held;
	f->mark_interval_us =
	    cfg->mark_interval_ms > UINT64_MAX / 1000u ? UINT64_MAX : cfg->mark_interval_ms * 1000u;

	rr_status_t st = rr_mutex_init(&f->mu);

	if (st != RR_OK) {
		rr_free(f);
		return st;
	}

	st = rr_cond_init(&f->cv);

	if (st != RR_OK) {
		rr_mutex_destroy(&f->mu);
		rr_free(f);
		return st;
	}

	st = rr_mutex_init(&f->sync_mu);

	if (st != RR_OK) {
		rr_cond_destroy(&f->cv);
		rr_mutex_destroy(&f->mu);
		rr_free(f);
		return st;
	}

	st = rr_cond_init(&f->sync_cv);

	if (st == RR_OK) {
		st = rr_thread_create(&f->thread, rr_flusher_run, f);

		if (st != RR_OK) {
			rr_cond_destroy(&f->sync_cv);
		}
	}

	if (st != RR_OK) {
		rr_mutex_destroy(&f->sync_mu);
		rr_cond_destroy(&f->cv);
		rr_mutex_destroy(&f->mu);
		rr_free(f);
		return st;
	}

	RR_LOG_DEBUG("flusher started, idle poll %u ms", (unsigned) f->poll_ms);
	*out = f;
	return RR_OK;
}

void rr_flusher_stop(rr_flusher_t *f)
{
	atomic_store(&f->stopping, true);
	rr_flusher_wake(f);

	rr_status_t st = rr_thread_join(&f->thread, NULL);

	RR_UNUSED(st);
	RR_LOG_DEBUG("flusher stopped");
	rr_cond_destroy(&f->sync_cv);
	rr_mutex_destroy(&f->sync_mu);
	rr_cond_destroy(&f->cv);
	rr_mutex_destroy(&f->mu);
	rr_txlog_buf_free(&f->rbuf);
	rr_free(f);
}
