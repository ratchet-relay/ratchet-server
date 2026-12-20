/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/assert.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/txn_payload.h"
#include "ratchet/platform/clock.h"
#include "ratchet/storage/segment.h"
#include "txn_writer_internal.h"

#define FULL_LOG_US 1000000ull
#define RETRY_US ((uint64_t) RR_APPLY_WRITER_RETRY_MS * 1000u)

static bool retryable(rr_status_t st)
{
	return st == RR_ERR_NOSPACE || st == RR_ERR_NOMEM;
}

static rr_status_t stall_of(const apply_writer_t *w)
{
	return (rr_status_t) atomic_load_explicit(&w->stall_st, memory_order_acquire);
}

static void backlog_release(apply_store_t *s, uint64_t bytes)
{
	if (bytes != 0) {
		atomic_fetch_sub_explicit(s->backlog_used, bytes, memory_order_relaxed);
	}
}

static bool spilled(const apply_writer_t *w)
{
	return w->spill_head < w->spill_count;
}

static uint32_t writer_of(const apply_store_t *s, uint32_t topic_id, uint32_t part)
{
	return (uint32_t) (((uint64_t) topic_id * 31u + part) % s->writer_count);
}

/* Free what the item r owns. */
static void free_own(const apply_wrun_t *r)
{
	switch (r->kind) {
		case APPLY_WRUN_RUN:
			rr_apply_prepared_buf_release(r->own.shared);
			break;
		case APPLY_WRUN_SYNC:
			rr_free(r->own.sizes);
			break;
		case APPLY_WRUN_TABLE_ADD:
		case APPLY_WRUN_TABLE_DEF:
			rr_free(r->own.table);
			break;
		default:
			break;
	}
}

/* A store thread hands a roll to the Raft thread, which runs rolled and the seal of the ids. */
static void note_rolled(apply_store_t *s, const apply_wreport_t *rep)
{
	apply_note_t n = {.first_seq = rep->first_seq,
	                  .topic_id = rep->topic_id,
	                  .part = rep->part,
	                  .kind = (uint8_t) APPLY_NOTE_ROLLED};

	n.u.roll.sealed = rep->sealed;
	n.u.roll.fresh = rep->fresh;
	rr_apply_store_note(s, &n);
}

/* A run of a topic dropped after it was queued: the roll still swaps handles, nothing is visible.
 */
static rr_status_t take_gone(apply_store_t *s, const apply_wreport_t *rep)
{
	rr_status_t st = rep->status;

	if (rep->sealed != NULL && s->running) {
		note_rolled(s, rep);
	} else if (rep->sealed != NULL) {
		rr_status_t rs = s->topic_ops.rolled != NULL
		                     ? s->topic_ops.rolled(s->topic_ops.ctx, rep->sealed, rep->fresh)
		                     : RR_OK;

		st = st == RR_OK ? rs : st;
		rr_segment_close(rep->sealed);
	}

	if (st != RR_OK) {
		s->failed = true;
	}

	return st;
}

/* The apply thread's part of a written run: the roll, the sealed file, then visible. */
static rr_status_t take_report(apply_store_t *s, const apply_wreport_t *rep)
{
	size_t ti = rr_apply_store_find(s, rep->topic_id);

	if (ti == SIZE_MAX) {
		return take_gone(s, rep);
	}

	apply_store_topic_t *t = &s->topics[ti];
	apply_store_part_t *part = &t->parts[rep->part];
	rr_status_t st = rep->status;

	if (rep->sealed != NULL) {
		part->seg = rep->fresh;
	}

	if (rep->sealed != NULL && s->running) {
		note_rolled(s, rep);
	} else if (rep->sealed != NULL) {
		rr_status_t rs = s->topic_ops.rolled != NULL
		                     ? s->topic_ops.rolled(s->topic_ops.ctx, rep->sealed, rep->fresh)
		                     : RR_OK;

		st = st == RR_OK ? rs : st;
		rr_apply_note_sealed(s->owner, rep->topic_id, rep->part, rep->sealed, rep->first_seq);
	}

	if (st != RR_OK) {
		s->failed = true;
		return st;
	}

	rr_apply_visible_done(s, t, rep->ticket);
	return RR_OK;
}

/* The sizes a writer synced go into the checkpoint. */
static void fill_sizes(apply_ckpt_t *ck, const apply_wsizes_t *sizes)
{
	size_t ci = 0;

	for (size_t i = 0; i < sizes->count; i++) {
		const apply_wsize_t *p = &sizes->at[i];

		while (ci < ck->cap.topic_count && ck->cap.topics[ci].topic_id < p->topic_id) {
			ci++;
		}

		RR_ASSERT(ci < ck->cap.topic_count && ck->cap.topics[ci].topic_id == p->topic_id &&
		          p->part < ck->cap.topics[ci].partition_count);
		ck->cap.topics[ci].active_bytes[p->part] = p->bytes;
	}
}

/* The apply thread's part of a SYNC: the sizes of w's partitions go into the pending checkpoint. */
static void take_sync(apply_store_t *s, const apply_writer_t *w, const apply_wrun_t *r,
                      const apply_wreport_t *rep)
{
	apply_ckpt_t *ck = s->ckpt;

	if (ck == NULL || r->generation != ck->generation) {
		return;
	}

	ck->acks_left--;

	if (rep->status != RR_OK) {
		if (ck->status == RR_OK) {
			RR_LOG_ERROR("a writer cannot sync its partitions for the checkpoint, status %d "
			             "(group = %u, log index = %llu)",
			             (int) rep->status, (unsigned) w->env.group_id,
			             (unsigned long long) ck->index);
			ck->status = rep->status;
		}
	} else {
		fill_sizes(ck, r->own.sizes);
	}

	if (ck->acks_left == 0) {
		s->ckpt = NULL;
		rr_apply_store_ckpt_done(s, ck);
	}
}

/* Delete the files below the floors of a detach whose writers all passed its entry. */
static void run_detach(apply_store_t *s, const apply_detach_t *d)
{
	size_t ti = rr_apply_store_find(s, d->topic_id);

	if (ti == SIZE_MAX || !s->topics[ti].has_def || s->topic_ops.detach == NULL) {
		return;
	}

	const apply_store_topic_t *t = &s->topics[ti];

	for (uint32_t p = 0; p < d->part_count; p++) {
		if (d->floors[p] == 0) {
			continue;
		}

		rr_status_t st = s->topic_ops.detach(s->topic_ops.ctx, &t->def, p, d->floors[p], d->index);

		if (st != RR_OK) {
			RR_LOG_WARN("cannot delete old topic segments, status %d (topic_id = %u, partition = "
			            "%u)",
			            (int) st, (unsigned) d->topic_id, (unsigned) p);
		}
	}
}

/* Delete the files of d, or hand d to the Raft thread when a store runs. Takes over d. */
static void finish_detach(apply_store_t *s, apply_detach_t *d)
{
	if (s->running) {
		apply_note_t n = {.kind = (uint8_t) APPLY_NOTE_DETACH};

		n.u.own = d;
		rr_apply_store_note(s, &n);
		return;
	}

	if (d != NULL) {
		run_detach(s, d);
		rr_free(d);
	}
}

/* A writer passed the detach entry at index: the last one deletes its files. */
static void take_detach(apply_store_t *s, uint64_t index)
{
	for (size_t i = 0; i < s->detach_count; i++) {
		apply_detach_t *d = s->detaches[i];

		if (d->index != index) {
			continue;
		}

		if (--d->acks_left == 0) {
			memmove(&s->detaches[i], &s->detaches[i + 1],
			        (s->detach_count - i - 1) * sizeof(*s->detaches));
			s->detach_count--;
			finish_detach(s, d);
		}

		return;
	}
}

/* Hand the files of a dropped topic to drop_files, through the Raft thread when a store runs. */
static void drop_files(apply_store_t *s, const apply_drop_t *d)
{
	if (s->running) {
		apply_drop_t *own = rr_alloc(RR_MEM_TXN, sizeof(*own));

		if (own == NULL) {
			RR_LOG_ERROR("no memory to hand over a dropped topic, apply stopped (topic_id = %u)",
			             (unsigned) d->topic_id);
			s->failed = true;
			return;
		}

		*own = *d;

		apply_note_t n = {.topic_id = d->topic_id, .kind = (uint8_t) APPLY_NOTE_DROP};

		n.u.own = own;
		rr_apply_store_note(s, &n);
		return;
	}

	rr_status_t st = s->topic_ops.drop_files != NULL
	                     ? s->topic_ops.drop_files(s->topic_ops.ctx, &d->def, d->index)
	                     : RR_OK;

	if (st != RR_OK) {
		RR_LOG_WARN("cannot take away the files of a dropped topic, status %d (topic_id = %u)",
		            (int) st, (unsigned) d->topic_id);
	}
}

/* A writer passed the drop of topic_id: the last one hands the files to drop_files. */
static void take_drop(apply_store_t *s, uint32_t topic_id)
{
	for (size_t i = 0; i < s->drop_count; i++) {
		if (s->drops[i].topic_id != topic_id) {
			continue;
		}

		if (--s->drops[i].acks_left > 0) {
			return;
		}

		apply_drop_t d = s->drops[i];

		memmove(&s->drops[i], &s->drops[i + 1], (s->drop_count - i - 1) * sizeof(*s->drops));
		s->drop_count--;
		drop_files(s, &d);
		return;
	}
}

/* Take every report that w has published. The first failure is returned. */
static rr_status_t take_reports(apply_store_t *s, apply_writer_t *w)
{
	uint64_t done = atomic_load_explicit(&w->run_done, memory_order_acquire);
	rr_status_t first = RR_OK;

	while (w->run_taken < done) {
		size_t i = (size_t) (w->run_taken & (APPLY_WRITER_RUNS - 1u));
		const apply_wrun_t *r = &w->runs[i];
		rr_status_t st = RR_OK;

		if (r->kind == APPLY_WRUN_RUN) {
			st = take_report(s, &w->reports[i]);
			rr_apply_prepared_buf_release(r->own.shared);
		} else if (r->kind == APPLY_WRUN_SYNC) {
			take_sync(s, w, r, &w->reports[i]);
			rr_free(r->own.sizes);
		} else if (r->kind == APPLY_WRUN_DETACH) {
			take_detach(s, r->index);
		} else if (r->kind != APPLY_WRUN_WRITEBACK) {
			st = w->reports[i].status;
			free_own(r);

			if (r->kind == APPLY_WRUN_TABLE_REMOVE) {
				take_drop(s, r->topic_id);
			}
		}

		if (st != RR_OK && first == RR_OK) {
			RR_LOG_ERROR("a writer failed to write a partition run, status %d, apply stopped "
			             "(group = %u, log index = %llu, topic_id = %u, partition = %u)",
			             (int) st, (unsigned) w->env.group_id, (unsigned long long) r->index,
			             (unsigned) r->topic_id, (unsigned) r->run.part);
			s->failed = true;
			first = st;
		}

		w->slot_free = r->slot_at + r->run.count;
		w->run_taken++;
	}

	return first;
}

/* Sync or write back every partition of w. A failed writeback is logged: the next one retries. */
static void exec_barrier(apply_writer_t *w, const apply_wrun_t *r, apply_wreport_t *out)
{
	memset(out, 0, sizeof(*out));
	RR_ASSERT(r->kind != APPLY_WRUN_SYNC || r->own.sizes->count == w->part_count);

	for (size_t i = 0; i < w->part_count; i++) {
		rr_segment_t *seg = w->parts[i].seg;

		if (r->kind == APPLY_WRUN_WRITEBACK) {
			rr_status_t st = rr_segment_writeback(seg);

			if (st != RR_OK) {
				RR_LOG_ERROR("cannot start writing a topic segment to disk, status %d (group = %u, "
				             "topic_id = %u, partition = %u)",
				             (int) st, (unsigned) w->env.group_id, (unsigned) w->parts[i].topic_id,
				             (unsigned) w->parts[i].part);
			}

			continue;
		}

		rr_status_t st = rr_segment_sync(seg);

		if (st != RR_OK) {
			out->status = st;
			return;
		}

		r->own.sizes->at[i] = (apply_wsize_t) {.topic_id = w->parts[i].topic_id,
		                                       .part = w->parts[i].part,
		                                       .bytes = rr_segment_size_bytes(seg)};
	}
}

/* Take a topic out of the table of w. */
static void table_remove(apply_writer_t *w, uint32_t topic_id)
{
	size_t keep = 0;
	size_t def = SIZE_MAX;

	for (size_t i = 0; i < w->part_count; i++) {
		if (w->parts[i].topic_id == topic_id) {
			def = w->parts[i].def_at;
		} else {
			w->parts[keep++] = w->parts[i];
		}
	}

	w->part_count = keep;

	if (def == SIZE_MAX) {
		return;
	}

	memmove(&w->defs[def], &w->defs[def + 1], (w->def_count - def - 1) * sizeof(*w->defs));
	w->def_count--;

	for (size_t i = 0; i < w->part_count; i++) {
		if (w->parts[i].def_at > def) {
			w->parts[i].def_at--;
		}
	}
}

/* Put the partitions tb->parts of a new topic, sorted by part, in the table of w. All or none. */
static rr_status_t table_add(apply_writer_t *w, const apply_wtable_t *tb)
{
	size_t mine = tb->count;

	if (w->part_count + mine > w->part_cap) {
		size_t cap =
		    w->part_cap * 2 > w->part_count + mine ? w->part_cap * 2 : w->part_count + mine;
		apply_wpart_t *parts = rr_realloc(RR_MEM_TXN, w->parts, cap * sizeof(*parts));

		if (parts == NULL) {
			return RR_ERR_NOMEM;
		}

		w->parts = parts;
		w->part_cap = cap;
	}

	if (w->def_count == w->def_cap) {
		size_t cap = w->def_cap == 0 ? 4u : w->def_cap * 2;
		rr_topic_def_t *defs = rr_realloc(RR_MEM_TXN, w->defs, cap * sizeof(*defs));

		if (defs == NULL) {
			return RR_ERR_NOMEM;
		}

		w->defs = defs;
		w->def_cap = cap;
	}

	w->defs[w->def_count] = tb->def;

	size_t at = 0;

	while (at < w->part_count && w->parts[at].topic_id < tb->def.topic_id) {
		at++;
	}

	memmove(&w->parts[at + mine], &w->parts[at], (w->part_count - at) * sizeof(*w->parts));

	for (size_t i = 0; i < mine; i++) {
		w->parts[at + i] = tb->parts[i];
		w->parts[at + i].def_at = (uint32_t) w->def_count;
	}

	w->part_count += mine;
	w->def_count++;
	return RR_OK;
}

/* Give a topic of the table of w the definition def. */
static void table_def(apply_writer_t *w, const rr_topic_def_t *def)
{
	for (size_t i = 0; i < w->def_count; i++) {
		if (w->defs[i].topic_id == def->topic_id) {
			w->defs[i] = *def;
			return;
		}
	}
}

/* Do the table item r on w. */
static void exec_table(apply_writer_t *w, const apply_wrun_t *r, apply_wreport_t *out)
{
	memset(out, 0, sizeof(*out));
	out->topic_id = r->topic_id;

	if (r->kind == APPLY_WRUN_TABLE_REMOVE) {
		table_remove(w, r->topic_id);
	} else if (r->kind == APPLY_WRUN_TABLE_DEF) {
		table_def(w, &r->own.table->def);
	} else {
		out->status = table_add(w, r->own.table);
	}
}

/*
 * Do the run or table item r at the head of w into out. False when it found the disk full or no
 * memory: it stays at the head, w is stalled, and it is tried again once RETRY_US passed since the
 * last try.
 */
static bool exec_item(apply_writer_t *w, const apply_wrun_t *r, apply_wreport_t *out)
{
	uint64_t now = 0;
	bool stalled = stall_of(w) != RR_OK;

	if (stalled && (w->env.now(&now) != RR_OK || now - w->tried_us < RETRY_US)) {
		return false;
	}

	if (r->kind != APPLY_WRUN_RUN) {
		exec_table(w, r, out);
	} else {
		const apply_wrun_t *use = r;
		apply_wrun_t again;

		/* An earlier try made the roll: a second one would start a file with nothing before. */
		if (w->kept_sealed != NULL) {
			again = *r;
			again.run.roll = false;
			use = &again;
		}

		rr_apply_writer_exec(w, use, &w->slots[r->slot_at % APPLY_WRITER_SLOTS], out);

		if (w->kept_sealed != NULL) {
			out->sealed = w->kept_sealed;
			out->fresh = w->kept_fresh;
		}
	}

	if (!retryable(out->status)) {
		w->kept_sealed = NULL;
		w->kept_fresh = NULL;

		if (stalled) {
			atomic_store_explicit(&w->stall_st, RR_OK, memory_order_release);
		}

		return true;
	}

	w->kept_sealed = out->sealed;
	w->kept_fresh = out->fresh;

	if (!stalled && w->env.now(&now) != RR_OK) {
		now = 0;
	}

	w->tried_us = now;

	if (!stalled) {
		atomic_store_explicit(&w->stall_since_us, now, memory_order_relaxed);
	}

	atomic_store_explicit(&w->stall_st, (int) out->status, memory_order_release);
	return false;
}

/* Write the queued runs of w up to a stalled one and publish each report. Writer or manual mode. */
static void exec_queued(apply_writer_t *w)
{
	uint64_t head = atomic_load_explicit(&w->run_head, memory_order_acquire);
	uint64_t done = atomic_load_explicit(&w->run_done, memory_order_acquire);

	for (uint64_t n = done; n < head; n++) {
		size_t i = (size_t) (n & (APPLY_WRITER_RUNS - 1u));
		const apply_wrun_t *r = &w->runs[i];

		if (r->kind == APPLY_WRUN_SYNC || r->kind == APPLY_WRUN_WRITEBACK) {
			exec_barrier(w, r, &w->reports[i]);
		} else if (r->kind == APPLY_WRUN_DETACH) {
			memset(&w->reports[i], 0, sizeof(w->reports[i]));
		} else if (!exec_item(w, r, &w->reports[i])) {
			return;
		}

		atomic_store_explicit(&w->run_done, n + 1u, memory_order_release);
	}
}

/* Block until w publishes a report past the ones taken or stalls. The apply thread, runs queued. */
static void wait_report(apply_writer_t *w)
{
	if (rr_mutex_lock(&w->mu) != RR_OK) {
		return;
	}

	while (atomic_load_explicit(&w->run_done, memory_order_acquire) == w->run_taken &&
	       stall_of(w) == RR_OK) {
		if (rr_cond_wait(&w->cv, &w->mu) != RR_OK) {
			break;
		}
	}

	if (rr_mutex_unlock(&w->mu) != RR_OK) {
		RR_LOG_ERROR("cannot unlock a writer");
	}
}

/* A stalled writer sleeps until its next try is due, or it is told to stop. */
static void pause_stalled(apply_writer_t *w)
{
	uint64_t now = 0;
	uint64_t left = RETRY_US;

	if (w->env.now(&now) == RR_OK && now - w->tried_us < RETRY_US) {
		left = RETRY_US - (now - w->tried_us);
	}

	if (rr_mutex_lock(&w->mu) != RR_OK) {
		return;
	}

	rr_status_t st =
	    atomic_load(&w->stopping) ? RR_OK : rr_cond_timedwait(&w->cv, &w->mu, left / 1000u + 1u);

	if (rr_mutex_unlock(&w->mu) != RR_OK || (st != RR_OK && st != RR_ERR_TIMEOUT)) {
		RR_LOG_ERROR("a stalled writer cannot wait for its next try (group = %u)",
		             (unsigned) w->env.group_id);
	}
}

static void *writer_main(void *arg)
{
	apply_writer_t *w = arg;

	for (;;) {
		if (rr_mutex_lock(&w->mu) != RR_OK) {
			RR_LOG_ERROR("a writer cannot lock its queue and stops (group = %u)",
			             (unsigned) w->env.group_id);
			return NULL;
		}

		while (!atomic_load(&w->stopping) &&
		       atomic_load_explicit(&w->run_head, memory_order_acquire) ==
		           atomic_load_explicit(&w->run_done, memory_order_acquire)) {
			if (rr_cond_wait(&w->cv, &w->mu) != RR_OK) {
				break;
			}
		}

		/* A stalled run is left: the log holds it, the next start writes it. */
		bool stop = atomic_load(&w->stopping) &&
		            (atomic_load_explicit(&w->run_head, memory_order_acquire) ==
		                 atomic_load_explicit(&w->run_done, memory_order_acquire) ||
		             stall_of(w) != RR_OK);

		if (rr_mutex_unlock(&w->mu) != RR_OK || stop) {
			return NULL;
		}

		exec_queued(w);

		if (rr_mutex_lock(&w->mu) == RR_OK) {
			rr_status_t st = rr_cond_broadcast(&w->cv);

			if (rr_mutex_unlock(&w->mu) != RR_OK || st != RR_OK) {
				RR_LOG_ERROR("a writer cannot signal its reports (group = %u)",
				             (unsigned) w->env.group_id);
			}
		}

		if (w->wake != NULL) {
			w->wake(w->wake_ctx);
		}

		if (stall_of(w) != RR_OK) {
			pause_stalled(w);
		}
	}
}

/* Whether w has room for a run of n slots; if so, slot_next moves to its start. */
static bool reserve(apply_writer_t *w, size_t n)
{
	uint64_t at = w->slot_next % APPLY_WRITER_SLOTS;
	uint64_t pad = at + n > APPLY_WRITER_SLOTS ? APPLY_WRITER_SLOTS - at : 0;

	if (w->run_next - w->run_taken < APPLY_WRITER_RUNS &&
	    w->slot_next + pad + n - w->slot_free <= APPLY_WRITER_SLOTS) {
		w->slot_next += pad;
		return true;
	}

	return false;
}

/* Tell the writer thread of w that runs were queued. */
static rr_status_t wake_writer(apply_writer_t *w)
{
	if (w->manual) {
		return RR_OK;
	}

	if (rr_mutex_lock(&w->mu) != RR_OK) {
		return RR_ERR_IO;
	}

	rr_status_t st = rr_cond_broadcast(&w->cv);
	rr_status_t un = rr_mutex_unlock(&w->mu);

	return st != RR_OK ? st : un;
}

/* Queue item, whose n slots are already at slot_next, behind the runs of w. */
static void enqueue(apply_writer_t *w, apply_wrun_t *item, size_t n)
{
	item->slot_at = w->slot_next;
	w->slot_next += n;
	w->runs[w->run_next & (APPLY_WRITER_RUNS - 1u)] = *item;
	w->run_next++;
	atomic_store_explicit(&w->run_head, w->run_next, memory_order_release);
}

/* Move the runs that wait on the apply thread into the ring of w while it has room, in order. */
static rr_status_t hand_spill(apply_store_t *s, apply_writer_t *w)
{
	bool moved = false;

	while (spilled(w)) {
		apply_wspill_t *sp = &w->spill[w->spill_head];
		size_t n = sp->item.run.count;

		if (!reserve(w, n)) {
			break;
		}

		if (n > 0) {
			memcpy(&w->slots[w->slot_next % APPLY_WRITER_SLOTS], sp->slots, n * sizeof(*sp->slots));
		}

		rr_free(sp->slots);
		backlog_release(s, sp->bytes);
		enqueue(w, &sp->item, n);
		w->spill_head++;
		moved = true;
	}

	if (!spilled(w)) {
		w->spill_head = 0;
		w->spill_count = 0;

		if (w->parking) {
			w->parking = false;
			RR_LOG_INFO("no run waits for a busy writer any more (group = %u)",
			            (unsigned) w->env.group_id);
		}
	}

	return moved ? wake_writer(w) : RR_OK;
}

/* The bytes that a waiting item of n slots holds: its slots here and its messages in the entry. */
static uint64_t backlog_bytes(const apply_slot_t *slots, size_t n)
{
	uint64_t bytes = sizeof(apply_wspill_t) + (uint64_t) n * sizeof(*slots);

	for (size_t i = 0; i < n; i++) {
		bytes += RR_TXN_MSG_PREFIX_BYTES + slots[i].rec_bytes;
	}

	return bytes;
}

static bool backlog_take(apply_store_t *s, uint64_t bytes)
{
	if (s->backlog_used == NULL) {
		return false;
	}

	uint64_t used = atomic_fetch_add_explicit(s->backlog_used, bytes, memory_order_relaxed);

	if (used + bytes > s->backlog_limit) {
		atomic_fetch_sub_explicit(s->backlog_used, bytes, memory_order_relaxed);
		return false;
	}

	return true;
}

/* Log the wait on the full writer w, once per FULL_LOG_US. */
static void log_full(const apply_store_t *s, apply_writer_t *w)
{
	uint64_t now = 0;

	w->full_waits++;

	if (rr_clock_monotonic_us(&now) != RR_OK || now - w->full_logged_us < FULL_LOG_US) {
		return;
	}

	w->full_logged_us = now;

	if (s->backlog_used == NULL) {
		RR_LOG_DEBUG("the apply waits on a full writer (group = %u, waits = %llu)",
		             (unsigned) w->env.group_id, (unsigned long long) w->full_waits);
		return;
	}

	w->at_limit = true;
	RR_LOG_ERROR("the group answers nothing while the apply waits on a busy writer: the runs that "
	             "wait for writers are at the limit (max_writer_backlog_memory = %llu, group = %u, "
	             "waits = %llu)",
	             (unsigned long long) s->backlog_limit, (unsigned) w->env.group_id,
	             (unsigned long long) w->full_waits);
}

/*
 * Find the place of an item of n slots that holds bytes while it waits. *park false: the ring of w
 * has room and slot_next is its start. *park true: it goes to the spill, behind a stalled writer,
 * or behind a busy one with *taken bytes of the backlog. A busy writer with no backlog left is
 * waited on, taking its reports.
 */
static rr_status_t place(apply_store_t *s, apply_writer_t *w, size_t n, uint64_t bytes, bool *park,
                         uint64_t *taken)
{
	*park = false;
	*taken = 0;

	for (;;) {
		rr_status_t st = take_reports(s, w);

		if (st == RR_OK && spilled(w)) {
			st = hand_spill(s, w);
		}

		if (st != RR_OK) {
			return st;
		}

		if (!spilled(w) && reserve(w, n)) {
			break;
		}

		/* Without a backlog a spill is the one of a stall, and it has no limit. */
		if (stall_of(w) != RR_OK || (spilled(w) && s->backlog_used == NULL)) {
			*park = true;
			break;
		}

		if (backlog_take(s, bytes)) {
			if (!w->parking) {
				w->parking = true;
				RR_LOG_WARN("runs wait for a busy writer: messages are answered before they can "
				            "be read (group = %u, max_writer_backlog_memory = %llu)",
				            (unsigned) w->env.group_id, (unsigned long long) s->backlog_limit);
			}

			*park = true;
			*taken = bytes;
			break;
		}

		log_full(s, w);

		if (w->manual) {
			exec_queued(w);
		} else {
			wait_report(w);
		}
	}

	if (w->at_limit) {
		w->at_limit = false;
		RR_LOG_INFO("the apply waits on a busy writer no more (group = %u)",
		            (unsigned) w->env.group_id);
	}

	return RR_OK;
}

/*
 * Wait until every queued run of w is written, taking its reports. The first failure is returned;
 * a stalled writer returns its status at once.
 */
static rr_status_t drain_one(apply_store_t *s, apply_writer_t *w)
{
	rr_status_t first = RR_OK;

	for (;;) {
		if (w->manual) {
			exec_queued(w);
		}

		rr_status_t st = take_reports(s, w);

		first = first == RR_OK ? st : first;
		st = hand_spill(s, w);
		first = first == RR_OK ? st : first;

		if (w->run_taken == w->run_next && !spilled(w)) {
			return first;
		}

		st = stall_of(w);

		if (st != RR_OK) {
			return first != RR_OK ? first : st;
		}

		if (!w->manual) {
			wait_report(w);
		}
	}
}

/* Keep item and its slots on the apply thread until w has room again; bytes: its backlog. */
static rr_status_t spill_add(apply_writer_t *w, apply_wrun_t *item, const apply_slot_t *slots,
                             uint64_t bytes)
{
	if (w->spill_count == w->spill_cap) {
		size_t cap = w->spill_cap == 0 ? 8u : w->spill_cap * 2;
		apply_wspill_t *grown = rr_realloc(RR_MEM_TXN, w->spill, cap * sizeof(*grown));

		if (grown == NULL) {
			return RR_ERR_NOMEM;
		}

		w->spill = grown;
		w->spill_cap = cap;
	}

	apply_slot_t *own = NULL;
	size_t n = item->run.count;

	if (n > 0 && slots != NULL) {
		own = rr_alloc(RR_MEM_TXN, n * sizeof(*own));

		if (own == NULL) {
			return RR_ERR_NOMEM;
		}

		memcpy(own, slots, n * sizeof(*own));
	}

	if (item->kind == APPLY_WRUN_RUN && item->own.shared != NULL) {
		item->own.shared->refs++;
	}

	w->spill[w->spill_count++] = (apply_wspill_t) {.item = *item, .slots = own, .bytes = bytes};
	return RR_OK;
}

rr_status_t rr_apply_writer_push(apply_store_t *s, const apply_run_t *run,
                                 const apply_slot_t *slots, apply_prepared_buf_t *shared)
{
	apply_store_topic_t *t = &s->topics[run->topic_idx];
	apply_wreport_t rep = {
	    .topic_id = t->id, .part = run->part, .ticket = run->ticket, .first_seq = slots[0].seq};

	if (s->writer_count == 0) {
		apply_wenv_t env = {.roll = s->topic_ops.roll,
		                    .ctx = s->topic_ops.ctx,
		                    .writeback_bytes =
		                        atomic_load_explicit(&s->writeback_bytes, memory_order_acquire),
		                    .group_id = s->group_id};

#ifdef RR_TEST_HOOKS
		env.test_fail = s->test_fail;
		env.test_ctx = s->test_ctx;
#endif

		rep.status = rr_apply_run_exec(run, slots, &t->parts[run->part].seg, &t->def, s->views,
		                               s->segment_buf, &env, &rep.sealed, &rep.fresh);
		return take_report(s, &rep);
	}

	apply_writer_t *w = &s->writers[writer_of(s, t->id, run->part)];
	apply_wrun_t item = {.run = *run, .index = s->applied_index + 1u, .topic_id = t->id};

	item.own.shared = shared;

	/* Larger than the ring: written here while its writer is idle. */
	if (run->count > APPLY_WRITER_SLOTS) {
		rr_status_t st = drain_one(s, w);

		if (st != RR_OK) {
			return st;
		}

		rr_apply_writer_exec(w, &item, slots, &rep);
		return take_report(s, &rep);
	}

	bool park = false;
	uint64_t taken = 0;
	rr_status_t st = place(s, w, run->count, backlog_bytes(slots, run->count), &park, &taken);

	if (st != RR_OK) {
		return st;
	}

	if (park) {
		st = spill_add(w, &item, slots, taken);

		if (st != RR_OK) {
			backlog_release(s, taken);
		}

		return st;
	}

	apply_slot_t *dst = &w->slots[w->slot_next % APPLY_WRITER_SLOTS];

	memcpy(dst, slots, run->count * sizeof(*dst));

	if (shared != NULL) {
		shared->refs++;
	}

	enqueue(w, &item, run->count);
	return wake_writer(w);
}

/* The definition that the writers keep for t. */
static void def_of(const apply_store_topic_t *t, rr_topic_def_t *out)
{
	if (t->has_def) {
		*out = t->def;
	} else {
		memset(out, 0, sizeof(*out));
		out->topic_id = t->id;
	}
}

/* The partitions of t on writer wi. */
static size_t mine_of(const apply_store_t *s, const apply_store_topic_t *t, uint32_t wi)
{
	size_t mine = 0;

	for (uint32_t p = 0; p < t->part_count; p++) {
		mine += writer_of(s, t->id, p) == wi ? 1u : 0u;
	}

	return mine;
}

/* Queue the barrier or table item behind the runs of w, or spill it. It owns item's payload. */
static rr_status_t post_one(apply_store_t *s, apply_writer_t *w, apply_wrun_t *item)
{
	bool park = false;
	uint64_t taken = 0;
	rr_status_t st = place(s, w, 0, backlog_bytes(NULL, 0), &park, &taken);

	if (st == RR_OK && park) {
		st = spill_add(w, item, NULL, taken);

		if (st != RR_OK) {
			backlog_release(s, taken);
		}
	} else if (st == RR_OK) {
		enqueue(w, item, 0);
		return wake_writer(w);
	}

	if (st != RR_OK) {
		free_own(item);
	}

	return st;
}

/* The partitions of every topic on writer wi. */
static size_t writer_parts(const apply_store_t *s, uint32_t wi)
{
	size_t n = 0;

	for (size_t t = 0; t < s->topic_count; t++) {
		n += mine_of(s, &s->topics[t], wi);
	}

	return n;
}

rr_status_t rr_apply_writer_post(apply_store_t *s, apply_wrun_kind_t kind, uint64_t generation)
{
	for (uint32_t i = 0; i < s->writer_count; i++) {
		apply_writer_t *w = &s->writers[i];

		/* A writeback is advice: a stalled writer skips it, so the spill holds one entry at most.
		 */
		if (kind == APPLY_WRUN_WRITEBACK && (stall_of(w) != RR_OK || spilled(w))) {
			continue;
		}

		apply_wrun_t item = {
		    .index = s->applied_index + 1u, .generation = generation, .kind = (uint8_t) kind};

		if (kind == APPLY_WRUN_SYNC) {
			size_t n = writer_parts(s, i);

			item.own.sizes =
			    rr_alloc(RR_MEM_TXN, sizeof(apply_wsizes_t) + n * sizeof(apply_wsize_t));

			if (item.own.sizes == NULL) {
				return RR_ERR_NOMEM;
			}

			item.own.sizes->count = n;
		}

		rr_status_t st = post_one(s, w, &item);

		if (st != RR_OK) {
			return st;
		}

		if (kind == APPLY_WRUN_SYNC) {
			s->ckpt->acks_left++;
		}
	}

	return RR_OK;
}

void rr_apply_writer_exec(apply_writer_t *w, const apply_wrun_t *r, const apply_slot_t *slots,
                          apply_wreport_t *out)
{
	memset(out, 0, sizeof(*out));
	out->topic_id = r->topic_id;
	out->part = r->run.part;
	out->ticket = r->run.ticket;
	out->first_seq = slots[0].seq;

	size_t lo = 0;
	size_t hi = w->part_count;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		const apply_wpart_t *p = &w->parts[mid];

		if (p->topic_id < r->topic_id || (p->topic_id == r->topic_id && p->part < r->run.part)) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}

	RR_ASSERT(lo < w->part_count && w->parts[lo].topic_id == r->topic_id &&
	          w->parts[lo].part == r->run.part);

	if (r->run.count > w->view_cap) {
		rr_message_view_t *views = rr_realloc(RR_MEM_TXN, w->views, r->run.count * sizeof(*views));

		if (views == NULL) {
			out->status = RR_ERR_NOMEM;
			return;
		}

		w->views = views;
		w->view_cap = r->run.count;
	}

	apply_wpart_t *p = &w->parts[lo];

	out->status = rr_apply_run_exec(&r->run, slots, &p->seg, &w->defs[p->def_at], w->views,
	                                w->segment_buf, &w->env, &out->sealed, &out->fresh);
}

/* A table item of t for writer wi, with its partitions when parts is set. NULL for no memory. */
static apply_wtable_t *table_of(const apply_store_t *s, const apply_store_topic_t *t, uint32_t wi,
                                bool parts)
{
	size_t mine = parts ? mine_of(s, t, wi) : 0;
	apply_wtable_t *tb = rr_alloc(RR_MEM_TXN, sizeof(*tb) + mine * sizeof(tb->parts[0]));

	if (tb == NULL) {
		return NULL;
	}

	def_of(t, &tb->def);
	tb->count = 0;

	for (uint32_t p = 0; p < t->part_count && parts; p++) {
		if (writer_of(s, t->id, p) == wi) {
			tb->parts[tb->count++] =
			    (apply_wpart_t) {.topic_id = t->id, .part = p, .seg = t->parts[p].seg};
		}
	}

	return tb;
}

/* Post a table item of kind for t to each writer with a partition of t. */
static rr_status_t post_table(apply_store_t *s, const apply_store_topic_t *t,
                              apply_wrun_kind_t kind)
{
	for (uint32_t wi = 0; wi < s->writer_count; wi++) {
		if (mine_of(s, t, wi) == 0) {
			continue;
		}

		apply_wrun_t item = {
		    .index = s->applied_index + 1u, .topic_id = t->id, .kind = (uint8_t) kind};

		if (kind != APPLY_WRUN_TABLE_REMOVE) {
			item.own.table = table_of(s, t, wi, kind == APPLY_WRUN_TABLE_ADD);

			if (item.own.table == NULL) {
				return RR_ERR_NOMEM;
			}
		}

		rr_status_t st = post_one(s, &s->writers[wi], &item);

		if (st != RR_OK) {
			return st;
		}
	}

	return RR_OK;
}

rr_status_t rr_apply_writer_table_add(apply_store_t *s, const apply_store_topic_t *t)
{
	return post_table(s, t, APPLY_WRUN_TABLE_ADD);
}

rr_status_t rr_apply_writer_table_def(apply_store_t *s, const apply_store_topic_t *t)
{
	return post_table(s, t, APPLY_WRUN_TABLE_DEF);
}

rr_status_t rr_apply_writer_table_remove(apply_store_t *s, uint32_t topic_id)
{
	size_t ti = rr_apply_store_find(s, topic_id);

	if (ti == SIZE_MAX) {
		return RR_OK;
	}

	rr_status_t st = post_table(s, &s->topics[ti], APPLY_WRUN_TABLE_REMOVE);

	if (st != RR_OK) {
		s->failed = true;
	}

	return st;
}

/* The detaches of a dropped topic: their acks find nothing, and the leader may cut again. */
static void discard_detaches(apply_store_t *s, uint32_t topic_id)
{
	size_t keep = 0;

	for (size_t i = 0; i < s->detach_count; i++) {
		if (s->detaches[i]->topic_id == topic_id) {
			rr_free(s->detaches[i]);

			if (s->running) {
				finish_detach(s, NULL);
			}
		} else {
			s->detaches[keep++] = s->detaches[i];
		}
	}

	s->detach_count = keep;
}

rr_status_t rr_apply_writer_drop(apply_store_t *s, const apply_store_topic_t *t, uint64_t index)
{
	if (s->writer_count == 0) {
		apply_drop_t d = {.index = index, .topic_id = t->id};

		def_of(t, &d.def);
		drop_files(s, &d);
		return RR_OK;
	}

	discard_detaches(s, t->id);

	if (s->drop_count == s->drop_cap) {
		size_t cap = s->drop_cap == 0 ? 2u : s->drop_cap * 2;
		apply_drop_t *grown = rr_realloc(RR_MEM_TXN, s->drops, cap * sizeof(*grown));

		if (grown == NULL) {
			s->failed = true;
			return RR_ERR_NOMEM;
		}

		s->drops = grown;
		s->drop_cap = cap;
	}

	apply_drop_t *d = &s->drops[s->drop_count++];

	d->index = index;
	d->topic_id = t->id;
	d->acks_left = 0;
	def_of(t, &d->def);

	for (uint32_t wi = 0; wi < s->writer_count; wi++) {
		d->acks_left += mine_of(s, t, wi) > 0 ? 1u : 0u;
	}

	return rr_apply_writer_table_remove(s, t->id);
}

rr_status_t rr_apply_writer_detach(apply_store_t *s, const rr_detach_t *d, uint64_t index)
{
	apply_detach_t *dt = rr_alloc(RR_MEM_TXN, sizeof(*dt) + d->part_count * sizeof(dt->floors[0]));

	if (dt == NULL) {
		return RR_ERR_NOMEM;
	}

	dt->index = index;
	dt->topic_id = d->topic_id;
	dt->part_count = d->part_count;
	dt->acks_left = 0;
	memcpy(dt->floors, d->floors, d->part_count * sizeof(dt->floors[0]));

	for (uint32_t wi = 0; wi < s->writer_count; wi++) {
		for (uint32_t p = 0; p < d->part_count; p++) {
			if (d->floors[p] != 0 && writer_of(s, d->topic_id, p) == wi) {
				dt->acks_left++;
				break;
			}
		}
	}

	if (dt->acks_left == 0 && s->writer_count == 0) {
		finish_detach(s, dt);
		return RR_OK;
	}

	if (dt->acks_left == 0) {
		rr_free(dt);

		if (s->running) {
			finish_detach(s, NULL);
		}

		return RR_OK;
	}

	if (s->detach_count == s->detach_cap) {
		size_t cap = s->detach_cap == 0 ? 4u : s->detach_cap * 2;
		apply_detach_t **grown = rr_realloc(RR_MEM_TXN, s->detaches, cap * sizeof(*grown));

		if (grown == NULL) {
			rr_free(dt);
			return RR_ERR_NOMEM;
		}

		s->detaches = grown;
		s->detach_cap = cap;
	}

	s->detaches[s->detach_count++] = dt;

	for (uint32_t wi = 0; wi < s->writer_count; wi++) {
		for (uint32_t p = 0; p < d->part_count; p++) {
			if (d->floors[p] == 0 || writer_of(s, d->topic_id, p) != wi) {
				continue;
			}

			apply_wrun_t item = {
			    .index = index, .topic_id = d->topic_id, .kind = (uint8_t) APPLY_WRUN_DETACH};
			rr_status_t st = post_one(s, &s->writers[wi], &item);

			if (st != RR_OK) {
				return st;
			}

			break;
		}
	}

	return RR_OK;
}

bool rr_apply_detach_pending(const rr_apply_t *a)
{
	if (a->store.running) {
		return a->detach_wait > 0;
	}

	return a->store.detach_count > 0;
}

/* Undo the parts of writer w that start made. */
static void writer_free(apply_writer_t *w)
{
	rr_free(w->runs);
	rr_free(w->reports);
	rr_free(w->slots);
	rr_free(w->parts);
	rr_free(w->defs);
	rr_free(w->segment_buf);
	rr_free(w->views);
	rr_free(w->spill);
	rr_cond_destroy(&w->cv);
	rr_mutex_destroy(&w->mu);
}

static rr_status_t writer_init(apply_store_t *s, apply_writer_t *w,
                               const rr_apply_writers_config_t *cfg)
{
	rr_status_t st = rr_mutex_init(&w->mu);

	if (st != RR_OK) {
		return st;
	}

	st = rr_cond_init(&w->cv);

	if (st != RR_OK) {
		rr_mutex_destroy(&w->mu);
		return st;
	}

	w->runs = rr_zalloc(RR_MEM_TXN, APPLY_WRITER_RUNS, sizeof(*w->runs));
	w->reports = rr_zalloc(RR_MEM_TXN, APPLY_WRITER_RUNS, sizeof(*w->reports));
	w->slots = rr_zalloc(RR_MEM_TXN, APPLY_WRITER_SLOTS, sizeof(*w->slots));
	w->segment_buf = rr_alloc(RR_MEM_SEGMENT, RR_SEGMENT_BUF_BYTES);

	if (w->runs == NULL || w->reports == NULL || w->slots == NULL || w->segment_buf == NULL) {
		writer_free(w);
		return RR_ERR_NOMEM;
	}

	w->env = (apply_wenv_t) {.roll = s->topic_ops.roll,
	                         .ctx = s->topic_ops.ctx,
	                         .writeback_bytes =
	                             atomic_load_explicit(&s->writeback_bytes, memory_order_acquire),
	                         .group_id = s->group_id,
	                         .now = cfg->now != NULL ? cfg->now : rr_clock_monotonic_us};
#ifdef RR_TEST_HOOKS
	w->env.test_fail = cfg->test_fail;
	w->env.test_ctx = cfg->ctx;
#endif
	w->wake = cfg->wake;
	w->wake_ctx = cfg->ctx;
	w->manual = cfg->manual;
	return RR_OK;
}

rr_status_t rr_apply_writers_start(rr_apply_t *a, const rr_apply_writers_config_t *cfg)
{
	apply_store_t *s = &a->store;

#ifdef RR_TEST_HOOKS
	s->test_fail = cfg->test_fail;
	s->test_ctx = cfg->ctx;
#endif

	if (cfg->count == 0 || s->topic_ops.definitions_only) {
		return RR_OK;
	}

	if (s->writers != NULL) {
		return RR_ERR_INVALID;
	}

	s->backlog_used = cfg->backlog_used;
	s->backlog_limit = cfg->backlog_limit;

	s->writers = rr_zalloc(RR_MEM_TXN, cfg->count, sizeof(*s->writers));

	if (s->writers == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_status_t st = RR_OK;

	for (uint32_t i = 0; i < cfg->count && st == RR_OK; i++) {
		st = writer_init(s, &s->writers[i], cfg);

		if (st == RR_OK) {
			s->writer_count = i + 1u;
		}
	}

	/* No thread yet: the tables are filled here. */
	for (size_t t = 0; t < s->topic_count && st == RR_OK; t++) {
		for (uint32_t wi = 0; wi < s->writer_count && st == RR_OK; wi++) {
			if (mine_of(s, &s->topics[t], wi) == 0) {
				continue;
			}

			apply_wtable_t *tb = table_of(s, &s->topics[t], wi, true);

			st = tb != NULL ? table_add(&s->writers[wi], tb) : RR_ERR_NOMEM;
			rr_free(tb);
		}
	}

	for (uint32_t i = 0; i < s->writer_count && st == RR_OK && !cfg->manual; i++) {
		st = rr_thread_create(&s->writers[i].thread, writer_main, &s->writers[i]);
		s->writers[i].started = st == RR_OK;
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot start the writers of a group, status %d (group = %u, writer_threads "
		             "= %u)",
		             (int) st, (unsigned) s->group_id, (unsigned) cfg->count);
		rr_apply_writers_stop(a);
		return st;
	}

	RR_LOG_DEBUG("writers started (group = %u, writers = %u%s)", (unsigned) s->group_id,
	             (unsigned) cfg->count, cfg->manual ? ", manual" : "");
	return RR_OK;
}

rr_status_t rr_apply_writers_drain(rr_apply_t *a)
{
	return a->store.running ? RR_ERR_INVALID : rr_apply_writer_drain(&a->store);
}

rr_status_t rr_apply_writer_drain(apply_store_t *s)
{
	rr_status_t first = RR_OK;

	for (uint32_t i = 0; i < s->writer_count; i++) {
		rr_status_t st = drain_one(s, &s->writers[i]);

		first = first == RR_OK ? st : first;
	}

	return first;
}

rr_status_t rr_apply_writers_poll(rr_apply_t *a)
{
	return a->store.running ? RR_ERR_INVALID : rr_apply_writer_poll(&a->store);
}

rr_status_t rr_apply_writer_poll(apply_store_t *s)
{
	rr_status_t first = RR_OK;

	for (uint32_t i = 0; i < s->writer_count; i++) {
		rr_status_t st = take_reports(s, &s->writers[i]);

		first = first == RR_OK ? st : first;
		st = hand_spill(s, &s->writers[i]);
		first = first == RR_OK ? st : first;
	}

	return first;
}

bool rr_apply_writers_stalled(const rr_apply_t *a, rr_status_t *st, uint64_t *since_us)
{
	const apply_store_t *s = &a->store;

	bool any = false;

	for (uint32_t i = 0; i < s->writer_count; i++) {
		const apply_writer_t *w = &s->writers[i];
		rr_status_t ws = stall_of(w);

		if (ws == RR_OK) {
			continue;
		}

		uint64_t since = atomic_load_explicit(&w->stall_since_us, memory_order_relaxed);

		if (!any || since < *since_us) {
			*st = ws;
			*since_us = since;
		}

		any = true;
	}

	return any;
}

/*
 * After the join: the runs a stalled writer left. Its head run's report holds a roll it made,
 * which the apply takes; the rest only free their copies. The log still holds every one.
 */
static void drop_queued(apply_store_t *s, apply_writer_t *w)
{
	/* A try between the drain and the join may have written more. Its failures are logged. */
	rr_status_t st = take_reports(s, w);

	if (w->run_taken < w->run_next && stall_of(w) != RR_OK &&
	    w->runs[w->run_taken & (APPLY_WRITER_RUNS - 1u)].kind == APPLY_WRUN_RUN) {
		size_t i = (size_t) (w->run_taken & (APPLY_WRITER_RUNS - 1u));

		st = take_report(s, &w->reports[i]);
		rr_apply_prepared_buf_release(w->runs[i].own.shared);
		w->run_taken++;
	}

	RR_UNUSED(st);

	for (; w->run_taken < w->run_next; w->run_taken++) {
		free_own(&w->runs[w->run_taken & (APPLY_WRITER_RUNS - 1u)]);
	}

	for (size_t i = w->spill_head; i < w->spill_count; i++) {
		rr_free(w->spill[i].slots);
		backlog_release(s, w->spill[i].bytes);
		free_own(&w->spill[i].item);
	}

	w->spill_head = 0;
	w->spill_count = 0;
}

void rr_apply_writers_stop(rr_apply_t *a)
{
	if (a == NULL || a->store.writers == NULL) {
		return;
	}

	apply_store_t *s = &a->store;

	if (rr_apply_writer_drain(s) != RR_OK) {
		RR_LOG_WARN("the writers of a group stop after a failed run (group = %u)",
		            (unsigned) s->group_id);
	}

	for (uint32_t i = 0; i < s->writer_count; i++) {
		apply_writer_t *w = &s->writers[i];

		atomic_store(&w->stopping, true);

		if (w->started && rr_mutex_lock(&w->mu) == RR_OK) {
			rr_status_t st = rr_cond_broadcast(&w->cv);

			if (rr_mutex_unlock(&w->mu) != RR_OK || st != RR_OK) {
				RR_LOG_ERROR("cannot wake a writer to stop (group = %u)", (unsigned) s->group_id);
			}
		}

		if (w->started && rr_thread_join(&w->thread, NULL) != RR_OK) {
			RR_LOG_ERROR("cannot join a writer (group = %u)", (unsigned) s->group_id);
		}

		drop_queued(s, w);
		writer_free(w);
	}

	rr_free(s->writers);
	s->writers = NULL;
	s->writer_count = 0;

	/* A detach that a stalled writer held is not done: the log or the next retention does it. */
	for (size_t i = 0; i < s->detach_count; i++) {
		rr_free(s->detaches[i]);
	}

	rr_free(s->detaches);
	s->detaches = NULL;
	s->detach_count = 0;
	s->detach_cap = 0;

	/* A drop that a stalled writer held keeps its folder: the dead-topic sweep deletes it. */
	rr_free(s->drops);
	s->drops = NULL;
	s->drop_count = 0;
	s->drop_cap = 0;
}

uint64_t rr_apply_written_index(const rr_apply_t *a)
{
	if (a->store.running) {
		return atomic_load_explicit(&a->store.written, memory_order_acquire);
	}

	return rr_apply_writer_written(&a->store);
}

uint64_t rr_apply_writer_written(const apply_store_t *s)
{
	uint64_t written = s->applied_index;

	for (uint32_t i = 0; i < s->writer_count; i++) {
		const apply_writer_t *w = &s->writers[i];
		uint64_t done = atomic_load_explicit(&w->run_done, memory_order_acquire);

		uint64_t index = written;

		if (done < w->run_next) {
			index = w->runs[done & (APPLY_WRITER_RUNS - 1u)].index - 1u;
		} else if (spilled(w)) {
			index = w->spill[w->spill_head].item.index - 1u;
		}

		written = index < written ? index : written;
	}

	return written;
}
