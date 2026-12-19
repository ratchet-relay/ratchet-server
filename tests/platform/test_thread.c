/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>

#include "ratchet/platform/clock.h"
#include "ratchet/platform/cond.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/platform/thread.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define THREADS 4
#define INCREMENTS 10000

typedef struct shared {
	rr_mutex_t mu;
	rr_cond_t cv;
	long counter;
	int ready;
} shared_t;

static void *count_worker(void *arg)
{
	shared_t *s = arg;

	for (int i = 0; i < INCREMENTS; i++) {
		if (rr_mutex_lock(&s->mu) != RR_OK) {
			return NULL;
		}

		s->counter++;

		if (rr_mutex_unlock(&s->mu) != RR_OK) {
			return NULL;
		}
	}

	return s;
}

static void *signal_worker(void *arg)
{
	shared_t *s = arg;

	if (rr_mutex_lock(&s->mu) != RR_OK) {
		return NULL;
	}

	s->ready = 1;

	if (rr_cond_signal(&s->cv) != RR_OK || rr_mutex_unlock(&s->mu) != RR_OK) {
		return NULL;
	}

	return s;
}

static int test_mutex(shared_t *s)
{
	rr_thread_t t[THREADS];

	s->counter = 0;

	for (int i = 0; i < THREADS; i++) {
		CHECK(rr_thread_create(&t[i], count_worker, s) == RR_OK);
	}

	for (int i = 0; i < THREADS; i++) {
		void *res = NULL;

		CHECK(rr_thread_join(&t[i], &res) == RR_OK && res == s);
	}

	CHECK(s->counter == (long) THREADS * INCREMENTS);
	return 0;
}

static int test_cond(shared_t *s)
{
	rr_thread_t t;
	void *res = NULL;

	s->ready = 0;
	CHECK(rr_mutex_lock(&s->mu) == RR_OK);
	CHECK(rr_thread_create(&t, signal_worker, s) == RR_OK);

	while (!s->ready) {
		CHECK(rr_cond_wait(&s->cv, &s->mu) == RR_OK);
	}

	CHECK(rr_mutex_unlock(&s->mu) == RR_OK);
	CHECK(rr_thread_join(&t, &res) == RR_OK && res == s);
	return 0;
}

static int test_timeout(shared_t *s)
{
	CHECK(rr_mutex_lock(&s->mu) == RR_OK);
	CHECK(rr_cond_timedwait(&s->cv, &s->mu, 20) == RR_ERR_TIMEOUT);
	CHECK(rr_cond_timedwait(&s->cv, &s->mu, 1500) == RR_ERR_TIMEOUT);
	CHECK(rr_mutex_unlock(&s->mu) == RR_OK);
	return 0;
}

#define STACK_USE_BYTES (1u << 20)

static void *stack_worker(void *arg)
{
	volatile unsigned char buf[STACK_USE_BYTES];
	size_t pages = 0;

	for (size_t i = 0; i < sizeof(buf); i += 4096u) {
		buf[i] = 1;
	}

	for (size_t i = 0; i < sizeof(buf); i += 4096u) {
		pages += buf[i];
	}

	return pages == STACK_USE_BYTES / 4096u ? arg : NULL;
}

/* Above the default thread stack of musl (128 KB) and macOS (512 KB). */
static int test_stack_size(void)
{
	rr_thread_t t;
	void *res = NULL;
	int x = 0;

	CHECK(rr_thread_create(&t, stack_worker, &x) == RR_OK);
	CHECK(rr_thread_join(&t, &res) == RR_OK && res == &x);
	return 0;
}

/* A sleep below a millisecond and one of seconds and microseconds both last at least as asked. */
static int test_sleep_us(void)
{
	static const uint64_t waits[] = {250u, 1250500u};

	for (size_t i = 0; i < sizeof(waits) / sizeof(waits[0]); i++) {
		uint64_t start = 0;
		uint64_t end = 0;

		CHECK(rr_clock_monotonic_us(&start) == RR_OK);
		rr_clock_sleep_us(waits[i]);
		CHECK(rr_clock_monotonic_us(&end) == RR_OK);
		CHECK(end - start >= waits[i]);
	}

	return 0;
}

int main(void)
{
	shared_t s;

	CHECK(rr_mutex_init(&s.mu) == RR_OK);
	CHECK(rr_cond_init(&s.cv) == RR_OK);

	int rc =
	    test_mutex(&s) | test_cond(&s) | test_timeout(&s) | test_sleep_us() | test_stack_size();

	rr_cond_destroy(&s.cv);
	rr_mutex_destroy(&s.mu);

	if (rc == 0) {
		puts("thread ok");
	}

	return rc;
}
