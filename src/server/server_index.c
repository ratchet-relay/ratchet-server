/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/cond.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/platform/thread.h"
#include "ratchet/storage/idindex.h"
#include "ratchet/storage/segment_files.h"
#include "ratchet/storage/seqindex.h"
#include "ratchet/txn/apply.h"
#include "server_clock_internal.h"
#include "server_index_internal.h"
#include "server_state_internal.h"

#define TOPIC_PATH_MAX (RR_PATH_MAX + RR_TOPIC_NAME_MAX + 48)
#define STAGING_NAME_MAX 80u
#define RETRY_US (1000ull * 1000ull)
#define WAIT_SLICE_MS 10u

/* A guess: half the default Raft heartbeat (200 ms), so a wait never costs this node a term. */
#define WAIT_MAX_MS 100u

/* A guess, not measured: a job of 1 GB takes about 1 s on a laptop disk. */
#define RR_SRVIDX_HANG_US (60ull * 1000ull * 1000ull)

enum { JOB_RAFT, JOB_TODO, JOB_RUNNING, JOB_DONE };

typedef struct idx_job {
	struct idx_job *next; /* in the todo or the done list, under mu */
	struct idx_job *live; /* every job of the node. Raft thread */
	rr_server_group_t *g; /* Raft thread. NULL once the group is gone: the job only ends */
	uint32_t group_id;
	uint32_t topic_id;
	uint32_t part;
	uint32_t attempt;
	bool encrypted;
	bool has_sqx;  /* the staged .sqx is written */
	bool rebuild;  /* only the .idx of a sealed file that has none: no set, no install */
	bool waiting;  /* a failed job that waits RETRY_US. Raft thread */
	uint8_t where; /* under mu: JOB_* */
	uint64_t base;
	uint64_t below;
	uint64_t queued_us; /* server clock at the hand-off */
	uint64_t failed_us; /* server clock when the job last failed */
	rr_idset_t *ids;
	rr_segment_t *old;
	rr_status_t result;
	rr_idindex_t *ix;
	rr_idindex_entry_t *list; /* the ids below `below` first, then the others */
	size_t n_below;
	size_t n_rest;
	char name[STAGING_NAME_MAX]; /* the staged files are name.idx and name.sqx */
	char *dir;                   /* the topic folder */
} idx_job_t;

struct rr_srvidx {
	struct rr_server *srv;
	rr_mutex_t mu;
	rr_cond_t cv;      /* the thread waits for a job */
	rr_cond_t done_cv; /* rr_srvidx_wait waits for one to end */
	idx_job_t *todo;   /* under mu, oldest first */
	idx_job_t *todo_tail;
	idx_job_t *done; /* under mu */
	bool stopping;   /* under mu */
#ifdef RR_TEST_HOOKS
	bool held;          /* under mu: no new job starts */
	uint32_t fail_jobs; /* under mu: the next jobs fail before they write */
#endif
	_Atomic bool stop;           /* the running job ends at its next step */
	_Atomic uint32_t done_count; /* a hint for the tick; the lock orders the lists */
	idx_job_t *live;             /* Raft thread */
	size_t live_count;           /* Raft thread */
	uint64_t hang_warn_us;       /* Raft thread: the last ERROR about a stalled job, 0 for none */
	bool stalled;                /* Raft thread */
	bool started;
	rr_thread_t thread;
	char staging[RR_PATH_MAX + 16];
};

static rr_status_t staged_path(const rr_srvidx_t *x, const idx_job_t *j, const char *ext, char *out,
                               size_t cap)
{
	int n = snprintf(out, cap, "%s/%s.%s", x->staging, j->name, ext);

	return n < 0 || (size_t) n >= cap ? RR_ERR_INVALID : RR_OK;
}

static void unlock(rr_srvidx_t *x)
{
	rr_status_t st = rr_mutex_unlock(&x->mu);

	RR_UNUSED(st);
}

/* The sequence index is a speed-up: a failure only logs, and reads scan the file. */
static void write_sqx(const rr_srvidx_t *x, idx_job_t *j)
{
	char idx[TOPIC_PATH_MAX];
	char seg[TOPIC_PATH_MAX];
	rr_status_t st = staged_path(x, j, "sqx", idx, sizeof(idx));

	if (st == RR_OK) {
		st = rr_segment_seqindex_write(j->old, idx);
	}

	if (st == RR_ERR_NOT_FOUND) {
		RR_LOG_WARN("the sequence index entries of a sealed file are incomplete, reading the file "
		            "to make its index (topic_id = %u, partition = %u)",
		            (unsigned) j->topic_id, (unsigned) j->part);
		st = rr_segment_file_path(j->dir, j->part, j->base, seg, sizeof(seg));

		if (st == RR_OK) {
			st = rr_seqindex_build(seg, idx);
		}
	}

	j->has_sqx = st == RR_OK;

	if (st != RR_OK) {
		RR_LOG_WARN("cannot make the sequence index of a sealed file, reads scan the file (status "
		            "%d, topic_id = %u, partition = %u)",
		            (int) st, (unsigned) j->topic_id, (unsigned) j->part);
	}
}

static rr_status_t write_idx(const rr_srvidx_t *x, idx_job_t *j)
{
	char path[TOPIC_PATH_MAX];
	const uint8_t *kek = j->encrypted ? x->srv->kek : NULL;
	rr_status_t st = rr_idset_split(j->ids, j->below, &j->list, &j->n_below, &j->n_rest);

	if (st != RR_OK || j->n_below == 0 || atomic_load(&x->stop)) {
		return st;
	}

	st = staged_path(x, j, "idx", path, sizeof(path));

	if (st == RR_OK) {
		rr_idindex_config_t cfg = {.path = path,
		                           .group_id = j->group_id,
		                           .topic_id = j->topic_id,
		                           .partition = j->part,
		                           .base_offset = j->base,
		                           .kek = kek};

		st = rr_idindex_write(&cfg, j->list, j->n_below);
	}

	if (st == RR_OK && !atomic_load(&x->stop)) {
		st = rr_idindex_open(path, kek, &j->ix);
	}

	return st;
}

/* The .idx of a file that a crash left without one, from the file itself. */
static rr_status_t rebuild_idx(const rr_srvidx_t *x, idx_job_t *j)
{
	char seg[TOPIC_PATH_MAX];
	char path[TOPIC_PATH_MAX];
	const uint8_t *kek = j->encrypted ? x->srv->kek : NULL;
	rr_status_t st = rr_segment_file_path(j->dir, j->part, j->base, seg, sizeof(seg));

	if (st == RR_OK) {
		st = rr_server_collect_ids(seg, kek, &j->list, &j->n_below);
	}

	if (st == RR_OK) {
		st = staged_path(x, j, "idx", path, sizeof(path));
	}

	if (st == RR_OK && !atomic_load(&x->stop)) {
		rr_idindex_config_t cfg = {.path = path,
		                           .group_id = j->group_id,
		                           .topic_id = j->topic_id,
		                           .partition = j->part,
		                           .base_offset = j->base,
		                           .kek = kek};

		st = rr_idindex_write(&cfg, j->list, j->n_below);
	}

	return st;
}

static void run_job(const rr_srvidx_t *x, idx_job_t *j, bool fail)
{
	if (fail) {
		j->result = RR_ERR_IO;
		return;
	}

	if (j->rebuild) {
		j->result = rebuild_idx(x, j);
		return;
	}

	if (!j->has_sqx) {
		write_sqx(x, j);
	}

	j->result = atomic_load(&x->stop) ? RR_ERR_IO : write_idx(x, j);
}

/* Under mu. */
static bool held(const rr_srvidx_t *x)
{
#ifdef RR_TEST_HOOKS
	return x->held;
#else
	RR_UNUSED(x);
	return false;
#endif
}

/* Under mu: the job just taken fails. */
static bool take_fail(rr_srvidx_t *x)
{
#ifdef RR_TEST_HOOKS
	bool fail = x->fail_jobs > 0;

	x->fail_jobs -= fail ? 1u : 0u;
	return fail;
#else
	RR_UNUSED(x);
	return false;
#endif
}

static idx_job_t *take(rr_srvidx_t *x, bool *fail)
{
	idx_job_t *j = NULL;
	rr_status_t st = rr_mutex_lock(&x->mu);

	if (st != RR_OK) {
		RR_LOG_ERROR("the index thread stops: the lock failed, status %d", (int) st);
		return NULL;
	}

	while ((x->todo == NULL || held(x)) && !x->stopping && st == RR_OK) {
		st = rr_cond_wait(&x->cv, &x->mu);
	}

	if (x->todo != NULL && !x->stopping && st == RR_OK) {
		j = x->todo;
		x->todo = j->next;
		x->todo_tail = x->todo != NULL ? x->todo_tail : NULL;
		j->next = NULL;
		j->where = JOB_RUNNING;
		*fail = take_fail(x);
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("the index thread stops: the wait failed, status %d", (int) st);
	}

	unlock(x);
	return j;
}

static void give_back(rr_srvidx_t *x, idx_job_t *j)
{
	if (rr_mutex_lock(&x->mu) != RR_OK) {
		RR_LOG_ERROR("the index thread cannot hand back a job: the lock failed");
		return;
	}

	j->next = x->done;
	j->where = JOB_DONE;
	x->done = j;
	atomic_fetch_add_explicit(&x->done_count, 1u, memory_order_relaxed);

	rr_status_t st = rr_cond_broadcast(&x->done_cv);

	RR_UNUSED(st);
	unlock(x);
	rr_server_wake(x->srv);
}

static void *idx_main(void *arg)
{
	rr_srvidx_t *x = arg;
	bool fail = false;

	for (idx_job_t *j = take(x, &fail); j != NULL; j = take(x, &fail)) {
		run_job(x, j, fail);
		give_back(x, j);
	}

	return NULL;
}

static rr_status_t wipe_entry(const char *name, void *ctx)
{
	char path[RR_PATH_MAX + 16 + STAGING_NAME_MAX + 8];
	const rr_srvidx_t *x = ctx;
	int n = snprintf(path, sizeof(path), "%s/%s", x->staging, name);

	if (n < 0 || (size_t) n >= sizeof(path)) {
		return RR_OK;
	}

	rr_status_t st = rr_file_unlink(path);

	if (st != RR_OK && st != RR_ERR_NOT_FOUND) {
		RR_LOG_WARN("cannot delete a staged index file, status %d (file = %s)", (int) st, path);
	}

	return RR_OK;
}

rr_status_t rr_srvidx_start(struct rr_server *srv)
{
	rr_srvidx_t *x = RR_NEW(RR_MEM_INDEX, rr_srvidx_t);

	if (x == NULL) {
		return RR_ERR_NOMEM;
	}

	x->srv = srv;

	rr_status_t st = rr_mutex_init(&x->mu);

	if (st != RR_OK) {
		rr_free(x);
		return st;
	}

	st = rr_cond_init(&x->cv);

	if (st != RR_OK) {
		rr_mutex_destroy(&x->mu);
		rr_free(x);
		return st;
	}

	st = rr_cond_init(&x->done_cv);

	if (st != RR_OK) {
		rr_cond_destroy(&x->cv);
		rr_mutex_destroy(&x->mu);
		rr_free(x);
		return st;
	}

	srv->idx = x;

	if (srv->cfg.global.data_dir[0] != '\0') {
		int n = snprintf(x->staging, sizeof(x->staging), "%s/.staging", srv->cfg.global.data_dir);

		st = n < 0 || (size_t) n >= sizeof(x->staging) ? RR_ERR_INVALID
		                                               : rr_dir_create_all(x->staging);

		if (st == RR_OK) {
			st = rr_dir_list(x->staging, wipe_entry, x);
		}

		if (st != RR_OK) {
			RR_LOG_ERROR("cannot make the index staging folder, status %d (data_dir = %s)",
			             (int) st, srv->cfg.global.data_dir);
			return st;
		}
	}

	st = rr_thread_create(&x->thread, idx_main, x);
	x->started = st == RR_OK;

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot start the index thread, status %d", (int) st);
	}

	return st;
}

static void unlink_staged(const rr_srvidx_t *x, const idx_job_t *j)
{
	static const char *const exts[] = {"idx", "sqx"};

	for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
		char path[TOPIC_PATH_MAX];
		rr_status_t st = staged_path(x, j, exts[i], path, sizeof(path));

		st = st == RR_OK ? rr_file_unlink(path) : st;

		if (st != RR_OK && st != RR_ERR_NOT_FOUND) {
			RR_LOG_WARN("cannot delete a staged index file, status %d (file = %s)", (int) st, path);
		}
	}
}

/* Drop the results of the last run, so that a retry starts clean. */
static void clear_result(idx_job_t *j)
{
	rr_idindex_close(j->ix);
	j->ix = NULL;
	rr_free(j->list);
	j->list = NULL;
	j->n_below = 0;
	j->n_rest = 0;
}

/* Raft thread: end a job that is in no queue. */
static void end_job(rr_srvidx_t *x, idx_job_t *j)
{
	for (idx_job_t **p = &x->live; *p != NULL; p = &(*p)->live) {
		if (*p == j) {
			*p = j->live;
			x->live_count--;
			break;
		}
	}

	clear_result(j);
	rr_segment_close(j->old);
	rr_idset_destroy(j->ids);
	rr_free(j->dir);
	rr_free(j);
}

static void discard(rr_srvidx_t *x, idx_job_t *j)
{
	unlink_staged(x, j);
	end_job(x, j);
}

static rr_status_t push(rr_srvidx_t *x, idx_job_t *j)
{
	rr_status_t st = rr_mutex_lock(&x->mu);

	if (st != RR_OK) {
		return st;
	}

	if (x->stopping) {
		unlock(x);
		return RR_ERR_INVALID;
	}

	j->next = NULL;
	j->where = JOB_TODO;

	if (x->todo_tail != NULL) {
		x->todo_tail->next = j;
	} else {
		x->todo = j;
	}

	x->todo_tail = j;
	st = rr_cond_signal(&x->cv);
	RR_UNUSED(st);
	unlock(x);
	return RR_OK;
}

static idx_job_t *new_job(rr_server_group_t *g, const rr_topic_def_t *def, uint32_t part,
                          uint64_t base)
{
	rr_srvidx_t *x = g->srv->idx;
	idx_job_t *j = x != NULL && x->staging[0] != '\0' ? RR_NEW(RR_MEM_INDEX, idx_job_t) : NULL;

	if (j == NULL) {
		return NULL;
	}

	j->g = g;
	j->group_id = g->id;
	j->topic_id = def->topic_id;
	j->part = part;
	j->encrypted = def->encrypted != 0;
	j->base = base;
	snprintf(j->name, sizeof(j->name), "g%u-t%u-p%u-%llu", (unsigned) g->id,
	         (unsigned) def->topic_id, (unsigned) part, (unsigned long long) base);

	char dir[TOPIC_PATH_MAX];

	if (rr_server_topic_dir(g, def->name, dir, sizeof(dir)) == RR_OK &&
	    rr_srvclock_us(&j->queued_us) == RR_OK) {
		j->dir = rr_alloc(RR_MEM_INDEX, strlen(dir) + 1u);
	}

	if (j->dir == NULL) {
		rr_free(j);
		return NULL;
	}

	memcpy(j->dir, dir, strlen(dir) + 1u);

	return j;
}

/* Queue a new job and track it. A refusal frees the job but not what it would hold. */
static rr_status_t queue_new(rr_srvidx_t *x, idx_job_t *j)
{
	rr_status_t st = push(x, j);

	if (st != RR_OK) {
		rr_free(j->dir);
		rr_free(j);
		return st;
	}

	j->live = x->live;
	x->live = j;
	x->live_count++;
	return RR_OK;
}

rr_status_t rr_srvidx_seal(void *ctx, const rr_topic_def_t *def, uint32_t part, rr_segment_t *old,
                           uint64_t below, rr_idset_t *ids)
{
	rr_server_group_t *g = ctx;
	idx_job_t *j = new_job(g, def, part, rr_segment_base_offset(old));

	if (j == NULL) {
		rr_segment_close(old);
		return g->srv->idx == NULL || g->srv->idx->staging[0] == '\0' ? RR_ERR_INVALID
		                                                              : RR_ERR_NOMEM;
	}

	j->below = below;
	j->old = old;
	j->ids = ids;

	/* A refusal leaves the set with the apply. */
	rr_status_t st = queue_new(g->srv->idx, j);

	if (st != RR_OK) {
		rr_segment_close(old);
	}

	return st;
}

rr_status_t rr_srvidx_rebuild(struct rr_server_group *g, const rr_topic_def_t *def, uint32_t part,
                              uint64_t base_offset)
{
	idx_job_t *j = new_job(g, def, part, base_offset);

	if (j == NULL) {
		return g->srv->idx == NULL || g->srv->idx->staging[0] == '\0' ? RR_ERR_INVALID
		                                                              : RR_ERR_NOMEM;
	}

	j->rebuild = true;
	return queue_new(g->srv->idx, j);
}

/* Move a staged file into the topic folder. A failure only logs: open makes the file again. */
static bool install_file(const rr_srvidx_t *x, const idx_job_t *j, const char *ext, char *to,
                         size_t cap)
{
	char from[TOPIC_PATH_MAX];
	rr_status_t st = staged_path(x, j, ext, from, sizeof(from));

	if (st == RR_OK) {
		st = strcmp(ext, "idx") == 0 ? rr_idindex_path(j->dir, j->part, j->base, to, cap)
		                             : rr_seqindex_path(j->dir, j->part, j->base, to, cap);
	}

	if (st == RR_OK) {
		st = rr_file_rename(from, to);
	}

	if (st != RR_OK) {
		RR_LOG_WARN("cannot move an index file into its partition folder, status %d (topic_id = "
		            "%u, partition = %u, file = %s)",
		            (int) st, (unsigned) j->topic_id, (unsigned) j->part, from);
	}

	return st == RR_OK;
}

static void wait_retry(idx_job_t *j, uint64_t now, rr_status_t st)
{
	j->attempt++;
	j->waiting = true;
	j->failed_us = now;
	RR_LOG_ERROR("cannot write the index of a sealed file, retrying in 1 s (status %d, topic_id = "
	             "%u, partition = %u, base offset = %llu, attempt %u)",
	             (int) st, (unsigned) j->topic_id, (unsigned) j->part, (unsigned long long) j->base,
	             (unsigned) j->attempt);
}

/* Raft thread: a job the worker handed back, or one whose install waited for memory. */
static void finish(rr_srvidx_t *x, idx_job_t *j, uint64_t now)
{
	rr_apply_t *a = j->g != NULL ? j->g->replay.apply : NULL;

	if (j->result != RR_OK) {
		if (a == NULL || !rr_apply_has_topic(a, j->topic_id)) {
			discard(x, j);
			return;
		}

		clear_result(j);
		wait_retry(j, now, j->result);
		return;
	}

	if (j->rebuild) {
		char to[TOPIC_PATH_MAX];

		if (a != NULL && rr_apply_has_topic(a, j->topic_id) &&
		    install_file(x, j, "idx", to, sizeof(to))) {
			RR_LOG_INFO("the id index of a sealed file is made again (topic_id = %u, partition "
			            "= %u, base offset = %llu)",
			            (unsigned) j->topic_id, (unsigned) j->part, (unsigned long long) j->base);
			end_job(x, j);
		} else {
			discard(x, j);
		}

		return;
	}

	rr_idindex_t *ix = j->ix;
	uint64_t max_seq = ix != NULL ? rr_idindex_max_seq(ix) : 0;
	rr_status_t st = a == NULL ? RR_ERR_NOT_FOUND
	                           : rr_apply_seal_done(a, j->topic_id, j->part, j->ids, ix,
	                                                j->list + j->n_below, j->n_rest);

	if (st == RR_ERR_NOT_FOUND) {
		discard(x, j);
		return;
	}

	if (st != RR_OK) {
		wait_retry(j, now, st);
		return;
	}

	/* The apply kept the index unless it ends below the window: then it closed it. */
	const _Atomic uint64_t *first = rr_apply_topic_first(a, j->topic_id);
	bool kept = ix != NULL && first != NULL && max_seq >= atomic_load(first);
	char to[TOPIC_PATH_MAX];

	j->ix = NULL;

	if (j->has_sqx) {
		(void) install_file(x, j, "sqx", to, sizeof(to));
	}

	if (ix != NULL && !kept) {
		unlink_staged(x, j);
	}

	if (kept && install_file(x, j, "idx", to, sizeof(to)) && rr_idindex_set_path(ix, to) != RR_OK) {
		RR_LOG_WARN("cannot follow a moved index file, its reads fail until the next open "
		            "(topic_id = %u, partition = %u)",
		            (unsigned) j->topic_id, (unsigned) j->part);
	}

	if (j->attempt > 0) {
		RR_LOG_INFO("the index of a sealed file is written after %u retries (topic_id = %u, "
		            "partition = %u, base offset = %llu)",
		            (unsigned) j->attempt, (unsigned) j->topic_id, (unsigned) j->part,
		            (unsigned long long) j->base);
	}

	end_job(x, j);
}

/* Raft thread: queue again a failed job, or install again one that waited for memory. */
static void retry_due(rr_srvidx_t *x, uint64_t now)
{
	idx_job_t *j = x->live;

	while (j != NULL) {
		idx_job_t *next = j->live;

		if (j->waiting && now - j->failed_us >= RETRY_US) {
			j->waiting = false;

			if (j->result == RR_OK) {
				finish(x, j, now);
			} else if (j->g == NULL || j->g->replay.apply == NULL ||
			           !rr_apply_has_topic(j->g->replay.apply, j->topic_id)) {
				discard(x, j);
			} else if (push(x, j) != RR_OK) {
				wait_retry(j, now, RR_ERR_INVALID);
			}
		}

		j = next;
	}
}

static void hang_check(rr_srvidx_t *x, uint64_t now)
{
	uint64_t oldest = 0;
	const idx_job_t *old = NULL;

	for (const idx_job_t *j = x->live; j != NULL; j = j->live) {
		if (now - j->queued_us > oldest) {
			oldest = now - j->queued_us;
			old = j;
		}
	}

	if (old == NULL || oldest < RR_SRVIDX_HANG_US) {
		if (x->stalled) {
			RR_LOG_INFO("the index of every sealed file is written again");
		}

		x->stalled = false;
		return;
	}

	x->stalled = true;

	if (x->hang_warn_us == 0 || now - x->hang_warn_us >= RETRY_US) {
		x->hang_warn_us = now;
		RR_LOG_ERROR("the index of a sealed file is not written after %llu ms (topic_id = %u, "
		             "partition = %u, base offset = %llu)",
		             (unsigned long long) (oldest / 1000u), (unsigned) old->topic_id,
		             (unsigned) old->part, (unsigned long long) old->base);
	}
}

static void install_done(rr_srvidx_t *x, uint64_t now)
{
	idx_job_t *done = NULL;

	if (atomic_load_explicit(&x->done_count, memory_order_relaxed) != 0 &&
	    rr_mutex_lock(&x->mu) == RR_OK) {
		done = x->done;
		x->done = NULL;
		atomic_store_explicit(&x->done_count, 0u, memory_order_relaxed);

		for (idx_job_t *j = done; j != NULL; j = j->next) {
			j->where = JOB_RAFT;
		}

		unlock(x);
	}

	while (done != NULL) {
		idx_job_t *j = done;

		done = j->next;
		j->next = NULL;
		finish(x, j, now);
	}
}

void rr_srvidx_tick(struct rr_server *srv)
{
	rr_srvidx_t *x = srv->idx;
	uint64_t now = 0;

	if (x == NULL || x->live == NULL || rr_srvclock_us(&now) != RR_OK) {
		return;
	}

	install_done(x, now);
	retry_due(x, now);
	hang_check(x, now);
}

void rr_srvidx_wait(void *ctx, const rr_topic_def_t *def, uint32_t part)
{
	rr_server_group_t *g = ctx;
	rr_srvidx_t *x = g->srv->idx;
	const idx_job_t *j = x != NULL ? x->live : NULL;
	uint64_t now = 0;

	while (j != NULL &&
	       (j->g != g || j->rebuild || j->topic_id != def->topic_id || j->part != part)) {
		j = j->live;
	}

	if (j == NULL || j->waiting || rr_mutex_lock(&x->mu) != RR_OK) {
		return;
	}

	rr_status_t st = RR_OK;

	/* The Raft thread runs every group of the node: it waits no longer than WAIT_MAX_MS. */
	for (uint32_t slept = 0; (j->where == JOB_TODO || j->where == JOB_RUNNING) && !x->stopping &&
	                         !(j->where == JOB_TODO && held(x)) && slept < WAIT_MAX_MS;
	     slept += WAIT_SLICE_MS) {
		st = rr_cond_timedwait(&x->done_cv, &x->mu, WAIT_SLICE_MS);

		if (st != RR_OK && st != RR_ERR_TIMEOUT) {
			break;
		}

		st = RR_OK;
	}

	unlock(x);

	if (st == RR_OK && rr_srvclock_us(&now) == RR_OK) {
		install_done(x, now);
	}
}

bool rr_srvidx_pinned(const rr_server_group_t *g, uint32_t topic_id, uint32_t part,
                      uint64_t base_offset)
{
	const rr_srvidx_t *x = g->srv->idx;

	for (const idx_job_t *j = x != NULL ? x->live : NULL; j != NULL; j = j->live) {
		if (j->g == g && j->topic_id == topic_id && j->part == part && j->base == base_offset) {
			return true;
		}
	}

	return false;
}

/* Raft thread: the apply of the job's group is gone, so nothing reads its set any more. */
static void drop_one(rr_srvidx_t *x, idx_job_t *j)
{
	bool now = true;

	if (rr_mutex_lock(&x->mu) != RR_OK) {
		j->g = NULL;
		return;
	}

	idx_job_t **list = j->where == JOB_TODO ? &x->todo : j->where == JOB_DONE ? &x->done : NULL;

	if (list != NULL) {
		idx_job_t *prev = NULL;

		while (*list != j) {
			prev = *list;
			list = &(*list)->next;
		}

		*list = j->next;

		if (j->where == JOB_TODO && x->todo_tail == j) {
			x->todo_tail = prev;
		}

		j->where = JOB_RAFT;
	} else if (j->where == JOB_RUNNING) {
		j->g = NULL;
		now = false;
	}

	unlock(x);

	if (now) {
		discard(x, j);
	}
}

void rr_srvidx_drop_group(rr_server_group_t *g)
{
	rr_srvidx_t *x = g->srv->idx;
	idx_job_t *j = x != NULL ? x->live : NULL;

	while (j != NULL) {
		idx_job_t *next = j->live;

		if (j->g == g) {
			drop_one(x, j);
		}

		j = next;
	}
}

bool rr_srvidx_stalled(const struct rr_server *srv)
{
	return srv->idx != NULL && srv->idx->stalled;
}

bool rr_srvidx_idle(const struct rr_server *srv)
{
	return srv->idx == NULL || srv->idx->live == NULL;
}

void rr_srvidx_stop(struct rr_server *srv)
{
	rr_srvidx_t *x = srv->idx;

	if (x == NULL) {
		return;
	}

	size_t never = 0;

	if (rr_mutex_lock(&x->mu) == RR_OK) {
		x->stopping = true;
		atomic_store(&x->stop, true);

		for (idx_job_t *j = x->todo; j != NULL; j = j->next) {
			never++;
		}

		x->todo = NULL;
		x->todo_tail = NULL;

		rr_status_t st = rr_cond_broadcast(&x->cv);

		RR_UNUSED(st);
		st = rr_cond_broadcast(&x->done_cv);
		RR_UNUSED(st);
		unlock(x);
	}

	if (x->started) {
		rr_status_t st = rr_thread_join(&x->thread, NULL);

		RR_UNUSED(st);
		x->started = false;
	}

	if (never > 0) {
		RR_LOG_INFO("%zu sealed files get their indexes when their groups open again", never);
	}

	/* Every job is in the live list, whatever queue it was in. */
	while (x->live != NULL) {
		discard(x, x->live);
	}

	rr_cond_destroy(&x->done_cv);
	rr_cond_destroy(&x->cv);
	rr_mutex_destroy(&x->mu);
	srv->idx = NULL;
	rr_free(x);
}

#ifdef RR_TEST_HOOKS
void rr_server_test_index_hold(rr_server_t *srv, bool hold)
{
	rr_srvidx_t *x = srv->idx;

	if (x != NULL && rr_mutex_lock(&x->mu) == RR_OK) {
		x->held = hold;

		rr_status_t st = rr_cond_broadcast(&x->cv);

		RR_UNUSED(st);
		unlock(x);
	}
}

void rr_server_test_index_fail(rr_server_t *srv, uint32_t jobs)
{
	rr_srvidx_t *x = srv->idx;

	if (x != NULL && rr_mutex_lock(&x->mu) == RR_OK) {
		x->fail_jobs = jobs;
		unlock(x);
	}
}
#endif
