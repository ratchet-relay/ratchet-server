/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <string.h>

#include "ext_manager_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/cond.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/platform/thread.h"

#define THREAD_MAGIC 0x52525448u
#define MUTEX_MAGIC 0x5252584du
#define COND_MAGIC 0x52524344u

struct rr_ext_thread {
	rr_thread_t t;
	rr_ext_thread_fn fn;
	void *arg;
	const ext_slot_t *slot;
	uint32_t magic;
};

struct rr_ext_mutex {
	rr_mutex_t m;
	struct rr_ext_mutex *prev;
	struct rr_ext_mutex *next;
	uint32_t magic;
};

struct rr_ext_cond {
	rr_cond_t c;
	struct rr_ext_cond *prev;
	struct rr_ext_cond *next;
	uint32_t magic;
};

static ext_slot_t *slot_of(void *host_ctx)
{
	return host_ctx;
}

void *rr_ext_handle_take(ext_slot_t *s, size_t n)
{
	void *p = rr_zalloc(RR_MEM_EXT, 1, n);

	if (p != NULL) {
		rr_ext_mem_add(s, (uint64_t) n + RR_MEM_HEADER_BYTES, 1, false);
	} else {
		rr_ext_mem_denied(s, n);
	}

	return p;
}

void rr_ext_handle_give(ext_slot_t *s, void *p)
{
	uint64_t bytes = (uint64_t) rr_mem_size(p) + RR_MEM_HEADER_BYTES;

	rr_free(p);
	rr_ext_mem_sub(s, bytes, false);
}

static bool lock_slot(ext_slot_t *s)
{
	return s->thr_mu_ready && rr_mutex_lock(&s->thr_mu) == RR_OK;
}

static void unlock_slot(ext_slot_t *s)
{
	rr_status_t st = rr_mutex_unlock(&s->thr_mu);

	RR_UNUSED(st);
}

/* The slot that started this thread, for a thread of rr_ext_thread. NULL on every other thread. */
static _Thread_local const ext_slot_t *g_worker_slot;

bool rr_ext_in_worker(const ext_slot_t *slot)
{
	return g_worker_slot == slot;
}

static void *thread_main(void *arg)
{
	struct rr_ext_thread *th = arg;

	g_worker_slot = th->slot;

	return th->fn(th->arg);
}

static int thread_start(void *host_ctx, rr_ext_thread_fn fn, void *arg, rr_ext_thread_t **t)
{
	ext_slot_t *s = slot_of(host_ctx);

	if (fn == NULL || t == NULL || !s->thr_mu_ready) {
		return RR_EXT_THREAD_INVALID;
	}

	struct rr_ext_thread *th = rr_ext_handle_take(s, sizeof(*th));

	if (th == NULL) {
		return RR_EXT_THREAD_FAILED;
	}

	th->fn = fn;
	th->arg = arg;
	th->slot = s;
	th->magic = THREAD_MAGIC;

	if (!lock_slot(s)) {
		rr_ext_handle_give(s, th);
		return RR_EXT_THREAD_FAILED;
	}

	size_t i = 0;

	while (i < RR_EXT_THREADS_MAX && s->threads[i] != NULL) {
		i++;
	}

	int rc = RR_EXT_THREAD_LIMIT;

	if (i < RR_EXT_THREADS_MAX) {
		rc = rr_thread_create(&th->t, thread_main, th) == RR_OK ? 0 : RR_EXT_THREAD_FAILED;
	}

	if (rc == 0) {
		s->threads[i] = th;
		s->thread_count++;
		*t = th;
	}

	unlock_slot(s);

	if (rc != 0) {
		rr_ext_handle_give(s, th);
	}

	return rc;
}

/* Take the thread out of the list. False when it is not live. */
static bool detach_thread(ext_slot_t *s, struct rr_ext_thread *th)
{
	bool found = false;

	if (!lock_slot(s)) {
		return false;
	}

	for (size_t i = 0; i < RR_EXT_THREADS_MAX && !found; i++) {
		if (s->threads[i] == th) {
			s->threads[i] = NULL;
			s->thread_count--;
			found = true;
		}
	}

	unlock_slot(s);
	return found;
}

static int join_and_free(ext_slot_t *s, struct rr_ext_thread *th, void **result)
{
	int rc = rr_thread_join(&th->t, result) == RR_OK ? 0 : RR_EXT_THREAD_INVALID;

	th->magic = 0;
	rr_ext_handle_give(s, th);
	return rc;
}

static int thread_join(void *host_ctx, rr_ext_thread_t *t, void **result)
{
	ext_slot_t *s = slot_of(host_ctx);

	if (t == NULL || !detach_thread(s, t)) {
		return RR_EXT_THREAD_INVALID;
	}

	return join_and_free(s, t, result);
}

static rr_ext_mutex_t *mutex_create(void *host_ctx)
{
	ext_slot_t *s = slot_of(host_ctx);
	struct rr_ext_mutex *m = s->thr_mu_ready ? rr_ext_handle_take(s, sizeof(*m)) : NULL;

	if (m == NULL) {
		return NULL;
	}

	if (rr_mutex_init(&m->m) != RR_OK || !lock_slot(s)) {
		rr_ext_handle_give(s, m);
		return NULL;
	}

	m->magic = MUTEX_MAGIC;
	m->next = s->mutexes;

	if (s->mutexes != NULL) {
		s->mutexes->prev = m;
	}

	s->mutexes = m;
	s->mutex_count++;
	unlock_slot(s);
	return m;
}

static void unlink_mutex(ext_slot_t *s, struct rr_ext_mutex *m)
{
	if (m->prev != NULL) {
		m->prev->next = m->next;
	} else {
		s->mutexes = m->next;
	}

	if (m->next != NULL) {
		m->next->prev = m->prev;
	}

	s->mutex_count--;
}

static void mutex_free(ext_slot_t *s, struct rr_ext_mutex *m)
{
	m->magic = 0;
	rr_mutex_destroy(&m->m);
	rr_ext_handle_give(s, m);
}

static void mutex_destroy(void *host_ctx, rr_ext_mutex_t *m)
{
	ext_slot_t *s = slot_of(host_ctx);

	if (m == NULL || m->magic != MUTEX_MAGIC || !lock_slot(s)) {
		return;
	}

	unlink_mutex(s, m);
	unlock_slot(s);
	mutex_free(s, m);
}

static int mutex_lock(void *host_ctx, rr_ext_mutex_t *m)
{
	RR_UNUSED(host_ctx);

	return m != NULL && m->magic == MUTEX_MAGIC && rr_mutex_lock(&m->m) == RR_OK ? 0 : -1;
}

static int mutex_unlock(void *host_ctx, rr_ext_mutex_t *m)
{
	RR_UNUSED(host_ctx);

	return m != NULL && m->magic == MUTEX_MAGIC && rr_mutex_unlock(&m->m) == RR_OK ? 0 : -1;
}

static rr_ext_cond_t *cond_create(void *host_ctx)
{
	ext_slot_t *s = slot_of(host_ctx);
	struct rr_ext_cond *c = s->thr_mu_ready ? rr_ext_handle_take(s, sizeof(*c)) : NULL;

	if (c == NULL) {
		return NULL;
	}

	if (rr_cond_init(&c->c) != RR_OK || !lock_slot(s)) {
		rr_ext_handle_give(s, c);
		return NULL;
	}

	c->magic = COND_MAGIC;
	c->next = s->conds;

	if (s->conds != NULL) {
		s->conds->prev = c;
	}

	s->conds = c;
	s->cond_count++;
	unlock_slot(s);
	return c;
}

static void unlink_cond(ext_slot_t *s, struct rr_ext_cond *c)
{
	if (c->prev != NULL) {
		c->prev->next = c->next;
	} else {
		s->conds = c->next;
	}

	if (c->next != NULL) {
		c->next->prev = c->prev;
	}

	s->cond_count--;
}

static void cond_free(ext_slot_t *s, struct rr_ext_cond *c)
{
	c->magic = 0;
	rr_cond_destroy(&c->c);
	rr_ext_handle_give(s, c);
}

static void cond_destroy(void *host_ctx, rr_ext_cond_t *c)
{
	ext_slot_t *s = slot_of(host_ctx);

	if (c == NULL || c->magic != COND_MAGIC || !lock_slot(s)) {
		return;
	}

	unlink_cond(s, c);
	unlock_slot(s);
	cond_free(s, c);
}

static bool pair_ok(const rr_ext_cond_t *c, const rr_ext_mutex_t *m)
{
	return c != NULL && m != NULL && c->magic == COND_MAGIC && m->magic == MUTEX_MAGIC;
}

static int cond_wait(void *host_ctx, rr_ext_cond_t *c, rr_ext_mutex_t *m)
{
	RR_UNUSED(host_ctx);

	return pair_ok(c, m) && rr_cond_wait(&c->c, &m->m) == RR_OK ? 0 : -1;
}

static int cond_timedwait(void *host_ctx, rr_ext_cond_t *c, rr_ext_mutex_t *m, uint64_t ms)
{
	RR_UNUSED(host_ctx);

	if (!pair_ok(c, m)) {
		return -1;
	}

	rr_status_t st = rr_cond_timedwait(&c->c, &m->m, ms);

	return st == RR_OK ? 0 : (st == RR_ERR_TIMEOUT ? 1 : -1);
}

static int cond_signal(void *host_ctx, rr_ext_cond_t *c)
{
	RR_UNUSED(host_ctx);

	return c != NULL && c->magic == COND_MAGIC && rr_cond_signal(&c->c) == RR_OK ? 0 : -1;
}

static int cond_broadcast(void *host_ctx, rr_ext_cond_t *c)
{
	RR_UNUSED(host_ctx);

	return c != NULL && c->magic == COND_MAGIC && rr_cond_broadcast(&c->c) == RR_OK ? 0 : -1;
}

void rr_ext_thread_init(ext_slot_t *slot)
{
	slot->thr_mu_ready = rr_mutex_init(&slot->thr_mu) == RR_OK;
}

static void join_left(ext_slot_t *s)
{
	if (s->thread_count > 0) {
		RR_LOG_WARN("the extension left %llu threads running, joining them (extension = %s)",
		            (unsigned long long) s->thread_count, s->name);
	}

	for (size_t i = 0; i < RR_EXT_THREADS_MAX; i++) {
		struct rr_ext_thread *th = s->threads[i];

		if (th == NULL) {
			continue;
		}

		s->threads[i] = NULL;
		s->thread_count--;
		int rc = join_and_free(s, th, NULL);

		RR_UNUSED(rc);
	}
}

void rr_ext_thread_destroy(ext_slot_t *slot)
{
	if (!slot->thr_mu_ready) {
		return;
	}

	/* The extension has shut down: nothing else calls these functions for this slot now. */
	join_left(slot);

	if (slot->mutex_count > 0) {
		RR_LOG_WARN("the extension left %llu mutexes undestroyed (extension = %s)",
		            (unsigned long long) slot->mutex_count, slot->name);
	}

	while (slot->mutexes != NULL) {
		struct rr_ext_mutex *m = slot->mutexes;

		unlink_mutex(slot, m);
		mutex_free(slot, m);
	}

	if (slot->cond_count > 0) {
		RR_LOG_WARN("the extension left %llu condition variables undestroyed (extension = %s)",
		            (unsigned long long) slot->cond_count, slot->name);
	}

	while (slot->conds != NULL) {
		struct rr_ext_cond *c = slot->conds;

		unlink_cond(slot, c);
		cond_free(slot, c);
	}

	rr_mutex_destroy(&slot->thr_mu);
	slot->thr_mu_ready = false;
}

void rr_ext_thread_fill(rr_ext_host_t *host)
{
	host->thread_start = thread_start;
	host->thread_join = thread_join;
	host->mutex_create = mutex_create;
	host->mutex_destroy = mutex_destroy;
	host->mutex_lock = mutex_lock;
	host->mutex_unlock = mutex_unlock;
	host->cond_create = cond_create;
	host->cond_destroy = cond_destroy;
	host->cond_wait = cond_wait;
	host->cond_timedwait = cond_timedwait;
	host->cond_signal = cond_signal;
	host->cond_broadcast = cond_broadcast;
}
