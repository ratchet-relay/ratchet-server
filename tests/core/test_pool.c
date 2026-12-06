/* SPDX-License-Identifier: AGPL-3.0-only */

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/core/pool.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define N 1000
#define THREADS 4

typedef struct {
	rr_pool_t *pool;
	void **objs;
} worker_t;

static void *worker(void *arg)
{
	worker_t *w = arg;

	for (int i = 0; i < N / THREADS; i++) {
		rr_pool_put_remote(w->pool, w->objs[i]);
	}

	return NULL;
}

static int test_basic(void)
{
	rr_pool_config_t cfg = {RR_MEM_DELIVERY, 24, 4, 2};
	rr_pool_t *p;
	CHECK(rr_pool_create(&cfg, &p) == RR_OK);
	void *objs[8];

	for (int i = 0; i < 8; i++) {
		objs[i] = rr_pool_get(p);
		CHECK(objs[i] != NULL);
		CHECK(((uintptr_t) objs[i] & 15u) == 0);
		memset(objs[i], 0xAB, 24);

		for (int j = 0; j < i; j++) {
			CHECK(objs[i] != objs[j]);
		}
	}

	CHECK(rr_pool_get(p) == NULL);
	rr_pool_stats_t s;
	rr_pool_get_stats(p, &s);
	CHECK(s.slots_in_use == 8 && s.slabs == 2 && s.exhausted_calls == 1 && s.object_size == 32);

	rr_pool_put(p, objs[3]);
	CHECK(rr_pool_get(p) == objs[3]);

	for (int i = 0; i < 8; i++) {
		rr_pool_put(p, objs[i]);
	}

	rr_pool_get_stats(p, &s);
	CHECK(s.slots_in_use == 0);
	rr_pool_destroy(p);

	rr_mem_stats_t m;
	rr_mem_get_stats(RR_MEM_DELIVERY, &m);
	CHECK(m.used_bytes == 0);
	return 0;
}

static int test_limit(void)
{
	rr_pool_config_t cfg = {RR_MEM_INDEX, 64, 100, 10};
	rr_pool_t *p;
	rr_mem_set_tag_limit(RR_MEM_INDEX, 1000);
	CHECK(rr_pool_create(&cfg, &p) == RR_OK);
	CHECK(rr_pool_get(p) == NULL);
	rr_pool_destroy(p);
	rr_mem_set_tag_limit(RR_MEM_INDEX, 0);
	return 0;
}

static int test_remote(void)
{
	rr_pool_config_t cfg = {RR_MEM_NET, 40, N / THREADS, THREADS};
	rr_pool_t *p;
	CHECK(rr_pool_create(&cfg, &p) == RR_OK);
	static void *objs[N];

	for (int i = 0; i < N; i++) {
		objs[i] = rr_pool_get(p);
		CHECK(objs[i] != NULL);
	}

	CHECK(rr_pool_get(p) == NULL);

	pthread_t th[THREADS];
	worker_t w[THREADS];

	for (int t = 0; t < THREADS; t++) {
		w[t] = (worker_t) {p, &objs[t * (N / THREADS)]};
		CHECK(pthread_create(&th[t], NULL, worker, &w[t]) == 0);
	}

	for (int t = 0; t < THREADS; t++) {
		pthread_join(th[t], NULL);
	}

	for (int i = 0; i < N; i++) {
		CHECK(rr_pool_get(p) != NULL);
	}

	rr_pool_stats_t s;
	rr_pool_get_stats(p, &s);
	CHECK(s.slabs == THREADS && s.remote_put_calls == N);
	rr_pool_destroy(p);
	return 0;
}

#define STAMP_AT 8u

static void *stamp_worker(void *arg)
{
	worker_t *w = arg;

	for (int i = 0; i < N / THREADS; i++) {
		uint32_t stamp = (uint32_t) i + 1u;

		memcpy((char *) w->objs[i] + STAMP_AT, &stamp, sizeof(stamp));
		rr_pool_put_remote(w->pool, w->objs[i]);
	}

	return NULL;
}

/* The owner takes slots while other threads still return them: TSan checks the handoff order. */
static int test_remote_concurrent(void)
{
	rr_pool_config_t cfg = {RR_MEM_NET, 40, N / THREADS, THREADS};
	rr_pool_t *p;
	CHECK(rr_pool_create(&cfg, &p) == RR_OK);
	static void *objs[N];

	for (int i = 0; i < N; i++) {
		objs[i] = rr_pool_get(p);
		CHECK(objs[i] != NULL);
	}

	pthread_t th[THREADS];
	worker_t w[THREADS];

	for (int t = 0; t < THREADS; t++) {
		w[t] = (worker_t) {p, &objs[t * (N / THREADS)]};
		CHECK(pthread_create(&th[t], NULL, stamp_worker, &w[t]) == 0);
	}

	int got = 0;
	int bad = 0;

	while (got < N) {
		void *o = rr_pool_get(p);

		if (o == NULL) {
			continue;
		}

		uint32_t stamp = 0;

		memcpy(&stamp, (char *) o + STAMP_AT, sizeof(stamp));
		bad += stamp == 0 || stamp > N / THREADS;
		got++;
	}

	for (int t = 0; t < THREADS; t++) {
		pthread_join(th[t], NULL);
	}

	CHECK(bad == 0);
	rr_pool_destroy(p);
	return 0;
}

int main(void)
{
	return test_basic() || test_limit() || test_remote() || test_remote_concurrent();
}
