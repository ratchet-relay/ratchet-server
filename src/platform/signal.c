/* SPDX-License-Identifier: Apache-2.0 */

#include <pthread.h>
#include <signal.h>
#include <string.h>

#include "ratchet/core/macros.h"
#include "ratchet/platform/signal.h"

/* SIGUSR2 only wakes the signal thread so that rr_signal_stop can join it. */
#define WAKE_SIGNAL SIGUSR2

static void make_set(sigset_t *set)
{
	sigemptyset(set);
	sigaddset(set, SIGINT);
	sigaddset(set, SIGTERM);
	sigaddset(set, SIGHUP);
	sigaddset(set, WAKE_SIGNAL);
}

const char *rr_signal_name(int signo)
{
	switch (signo) {
		case SIGINT:
			return "SIGINT";
		case SIGTERM:
			return "SIGTERM";
		case SIGHUP:
			return "SIGHUP";
		default:
			return "signal";
	}
}

static void *signal_main(void *arg)
{
	rr_signal_t *s = arg;
	sigset_t set;

	make_set(&set);

	for (;;) {
		int signo = 0;

		if (sigwait(&set, &signo) != 0) {
			continue;
		}

		if (signo == WAKE_SIGNAL) {
			break;
		}

		s->fn(signo == SIGHUP ? RR_SIGNAL_RELOAD : RR_SIGNAL_STOP, signo, s->ctx);
	}

	return NULL;
}

rr_status_t rr_signal_start(rr_signal_t *s, rr_signal_fn_t fn, void *ctx)
{
	sigset_t set;

	memset(s, 0, sizeof(*s));
	s->fn = fn;
	s->ctx = ctx;
	make_set(&set);

	if (pthread_sigmask(SIG_BLOCK, &set, NULL) != 0) {
		return RR_ERR_IO;
	}

	/* An inherited SIG_IGN drops a signal before sigwait; blocked, the default action never runs.
	 */
	static const int taken[] = {SIGINT, SIGTERM, SIGHUP, WAKE_SIGNAL};
	struct sigaction dfl;

	memset(&dfl, 0, sizeof(dfl));
	dfl.sa_handler = SIG_DFL;
	sigemptyset(&dfl.sa_mask);

	for (size_t i = 0; i < sizeof(taken) / sizeof(taken[0]); i++) {
		if (sigaction(taken[i], &dfl, NULL) != 0) {
			return RR_ERR_IO;
		}
	}

	if (rr_thread_create(&s->thread, signal_main, s) != RR_OK) {
		return RR_ERR_IO;
	}

	s->started = 1;
	return RR_OK;
}

void rr_signal_stop(rr_signal_t *s)
{
	if (!s->started) {
		return;
	}

	int rc = pthread_kill(s->thread.handle, WAKE_SIGNAL);

	RR_UNUSED(rc);

	rr_status_t st = rr_thread_join(&s->thread, NULL);

	RR_UNUSED(st);
	s->started = 0;
}
