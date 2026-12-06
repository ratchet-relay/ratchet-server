/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdbool.h>

#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/cond.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/platform/thread.h"
#include "ratchet/server/shutdown.h"

static _Atomic(const char *) g_step;
static _Atomic uint64_t g_step_us;

static rr_mutex_t g_mu;
static rr_cond_t g_cv;
static rr_thread_t g_thread;
static bool g_stop;
static bool g_running;
static uint64_t g_interval_ms;

static uint64_t now_us(void)
{
	uint64_t us = 0;

	return rr_clock_monotonic_us(&us) == RR_OK ? us : 0;
}

void rr_shutdown_step(const char *step)
{
	atomic_store(&g_step_us, now_us());
	atomic_store(&g_step, step);
	RR_LOG_WARN("shutdown: %s", step);
}

const char *rr_shutdown_current(uint64_t *elapsed_ms)
{
	const char *step = atomic_load(&g_step);
	uint64_t start = atomic_load(&g_step_us);
	uint64_t now = now_us();

	*elapsed_ms = now > start ? (now - start) / 1000u : 0;
	return step;
}

static void *watch_main(void *arg)
{
	RR_UNUSED(arg);

	if (rr_mutex_lock(&g_mu) != RR_OK) {
		return NULL;
	}

	while (!g_stop) {
		if (rr_cond_timedwait(&g_cv, &g_mu, g_interval_ms) == RR_ERR_TIMEOUT && !g_stop) {
			uint64_t ms = 0;
			const char *step = rr_shutdown_current(&ms);

			RR_LOG_WARN("shutdown still in progress: %s (running for %llu s)",
			            step != NULL ? step : "starting", (unsigned long long) (ms / 1000u));
		}
	}

	rr_status_t st = rr_mutex_unlock(&g_mu);

	RR_UNUSED(st);
	return NULL;
}

rr_status_t rr_shutdown_watch_start(uint64_t interval_ms)
{
	if (g_running) {
		return RR_OK;
	}

	if (rr_mutex_init(&g_mu) != RR_OK) {
		return RR_ERR_IO;
	}

	if (rr_cond_init(&g_cv) != RR_OK) {
		rr_mutex_destroy(&g_mu);
		return RR_ERR_IO;
	}

	g_stop = false;
	g_interval_ms = interval_ms;

	if (rr_thread_create(&g_thread, watch_main, NULL) != RR_OK) {
		rr_cond_destroy(&g_cv);
		rr_mutex_destroy(&g_mu);
		return RR_ERR_IO;
	}

	g_running = true;
	return RR_OK;
}

void rr_shutdown_watch_stop(void)
{
	if (!g_running) {
		return;
	}

	rr_status_t st = rr_mutex_lock(&g_mu);

	g_stop = true;
	RR_UNUSED(st);
	st = rr_cond_signal(&g_cv);
	RR_UNUSED(st);
	st = rr_mutex_unlock(&g_mu);
	RR_UNUSED(st);
	st = rr_thread_join(&g_thread, NULL);
	RR_UNUSED(st);
	rr_cond_destroy(&g_cv);
	rr_mutex_destroy(&g_mu);
	g_running = false;
}
