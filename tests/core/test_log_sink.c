/* SPDX-License-Identifier: AGPL-3.0-only */

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#include "ratchet/core/log.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define THREADS 4
#define ROUNDS 20000u
#define CALLS 200000u
#define SINK_WORK 64

/* Plain fields: the sink change is their only handoff between the test thread and the loggers. */
typedef struct {
	char kind;
	bool live;
} sink_ctx_t;

static sink_ctx_t slots[4];
static atomic_uint bad;
static atomic_uint calls;
static atomic_bool stop;

static void check_ctx(const sink_ctx_t *c, char kind)
{
	volatile unsigned work = 0;

	if (c->kind != kind || !c->live) {
		atomic_fetch_add(&bad, 1u);
	}

	for (unsigned i = 0; i < SINK_WORK; i++) {
		work += i;
	}

	if (!c->live) {
		atomic_fetch_add(&bad, 1u);
	}

	atomic_fetch_add(&calls, 1u);
}

static void sink_a(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	RR_UNUSED(level);
	RR_UNUSED(line);
	RR_UNUSED(len);
	check_ctx(ctx, 'a');
}

static void sink_b(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	RR_UNUSED(level);
	RR_UNUSED(line);
	RR_UNUSED(len);
	check_ctx(ctx, 'b');
}

static void sink_c(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	RR_UNUSED(level);
	RR_UNUSED(line);
	RR_UNUSED(len);
	check_ctx(ctx, 'c');
}

static void sink_d(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	RR_UNUSED(level);
	RR_UNUSED(line);
	RR_UNUSED(len);
	check_ctx(ctx, 'd');
}

static void *logger(void *arg)
{
	RR_UNUSED(arg);

	while (!atomic_load(&stop)) {
		RR_LOG_INFO("a line for the sink");
	}

	return NULL;
}

/* Installs its two slots in turn. The one it installed before is unused once a change returned. */
static void *changer(void *arg)
{
	static const rr_log_sink_fn fns[4] = {sink_a, sink_b, sink_c, sink_d};
	static const char kinds[4] = {'a', 'b', 'c', 'd'};
	const unsigned base = *(const unsigned *) arg;

	for (unsigned r = 1; r <= ROUNDS || atomic_load(&calls) < CALLS; r++) {
		sink_ctx_t *next = &slots[base + r % 2];
		sink_ctx_t *old = &slots[base + (r + 1) % 2];

		next->kind = kinds[base + r % 2];
		next->live = true;
		rr_log_set_sink(fns[base + r % 2], next);
		old->live = false;
		old->kind = '?';
	}

	return NULL;
}

/* Two threads change the sink while others log: a sink runs with its own ctx and never retired. */
static int test_swap(void)
{
	static const unsigned bases[2] = {0, 2};
	pthread_t th[THREADS];
	pthread_t ch[2];

	slots[0] = (sink_ctx_t) {'a', true};
	rr_log_set_sink(sink_a, &slots[0]);

	for (int t = 0; t < THREADS; t++) {
		CHECK(pthread_create(&th[t], NULL, logger, NULL) == 0);
	}

	for (int t = 0; t < 2; t++) {
		CHECK(pthread_create(&ch[t], NULL, changer, (void *) (uintptr_t) &bases[t]) == 0);
	}

	for (int t = 0; t < 2; t++) {
		pthread_join(ch[t], NULL);
	}

	atomic_store(&stop, true);

	for (int t = 0; t < THREADS; t++) {
		pthread_join(th[t], NULL);
	}

	rr_log_set_sink(NULL, NULL);
	CHECK(atomic_load(&bad) == 0);
	return 0;
}

static atomic_bool gate_old;
static atomic_bool gate_new;
static atomic_bool in_old;
static atomic_bool in_new;
static atomic_bool changed;

/* The first thread in stays until the gate opens. Later ones return at once. */
static void hold_first(atomic_bool *entered, const atomic_bool *gate)
{
	if (atomic_exchange(entered, true)) {
		return;
	}

	while (!atomic_load(gate)) {
	}
}

static void sink_old(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	RR_UNUSED(ctx);
	RR_UNUSED(level);
	RR_UNUSED(line);
	RR_UNUSED(len);
	hold_first(&in_old, &gate_old);
}

static void sink_new(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	RR_UNUSED(ctx);
	RR_UNUSED(level);
	RR_UNUSED(line);
	RR_UNUSED(len);
	hold_first(&in_new, &gate_new);
}

static void *log_until(void *arg)
{
	const atomic_bool *entered = arg;

	do {
		RR_LOG_INFO("one line");
	} while (!atomic_load(entered));

	return NULL;
}

static void *change(void *arg)
{
	RR_UNUSED(arg);
	rr_log_set_sink(sink_new, NULL);
	atomic_store(&changed, true);
	return NULL;
}

static bool wait_for(const atomic_bool *flag, time_t seconds)
{
	time_t end = time(NULL) + seconds;

	while (!atomic_load(flag)) {
		if (time(NULL) > end) {
			return false;
		}
	}

	return true;
}

/* A change waits for the thread in the old sink only: a thread held in the new one is no reason. */
static int test_new_sink_no_wait(void)
{
	pthread_t first;
	pthread_t second;
	pthread_t changer;

	rr_log_set_sink(sink_old, NULL);
	CHECK(pthread_create(&first, NULL, log_until, &in_old) == 0 && wait_for(&in_old, 10));
	CHECK(pthread_create(&changer, NULL, change, NULL) == 0);
	CHECK(pthread_create(&second, NULL, log_until, &in_new) == 0 && wait_for(&in_new, 10));
	CHECK(!atomic_load(&changed));
	atomic_store(&gate_old, true);

	bool ok = wait_for(&changed, 5);

	atomic_store(&gate_new, true);
	pthread_join(first, NULL);
	pthread_join(second, NULL);
	pthread_join(changer, NULL);
	rr_log_set_sink(NULL, NULL);
	CHECK(ok);
	return 0;
}

int main(void)
{
	int rc = test_swap() | test_new_sink_no_wait();

	if (rc == 0) {
		puts("log_sink ok");
	}

	return rc;
}
