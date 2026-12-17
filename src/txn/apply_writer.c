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

static uint32_t writer_of(const rr_apply_t *a, uint32_t topic_id, uint32_t part)
{
	return (uint32_t) (((uint64_t) topic_id * 31u + part) % a->writer_count);
}

/* The apply thread's part of a written run: the roll, the sealed file, then visible. */
static rr_status_t take_report(rr_apply_t *a, const apply_run_t *run, const apply_wreport_t *rep)
{
	size_t ti = rr_apply_find_topic(a, rep->topic_id);

	RR_ASSERT(ti != SIZE_MAX);

	apply_topic_t *t = &a->topics[ti];
	apply_part_t *part = &t->parts[rep->part];
	rr_status_t st = rep->status;

	if (run->roll) {
		part->roll_queued = false;
	}

	if (rep->sealed != NULL) {
		part->seg = rep->fresh;

		rr_status_t rs = a->topic_ops.rolled != NULL
		                     ? a->topic_ops.rolled(a->topic_ops.ctx, rep->sealed, rep->fresh)
		                     : RR_OK;

		st = st == RR_OK ? rs : st;
		rr_apply_seal_ids(a, t, rep->part, rep->sealed, rep->first_seq);
	}

	rr_free(rep->copy);

	if (st != RR_OK) {
		a->broken = true;
		return st;
	}

	rr_apply_visible_done(a, t, rep->ticket);
	return RR_OK;
}

/* The apply thread's part of a SYNC: the sizes of w's partitions go into the pending checkpoint. */
static void take_sync(rr_apply_t *a, const apply_writer_t *w, const apply_wrun_t *r,
                      const apply_wreport_t *rep)
{
	apply_ckpt_t *ck = &a->ckpt;

	if (!ck->pending || r->generation != ck->generation) {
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

		return;
	}

	size_t ci = 0;

	for (size_t i = 0; i < w->part_count; i++) {
		const apply_wpart_t *p = &w->parts[i];

		while (ci < ck->cap.topic_count && ck->cap.topics[ci].topic_id < p->topic_id) {
			ci++;
		}

		RR_ASSERT(ci < ck->cap.topic_count && ck->cap.topics[ci].topic_id == p->topic_id &&
		          p->part < ck->cap.topics[ci].partition_count);
		ck->cap.topics[ci].active_bytes[p->part] = w->sync_bytes[i];
	}
}

/* Take every report that w has published. The first failure is returned. */
static rr_status_t take_reports(rr_apply_t *a, apply_writer_t *w)
{
	uint64_t done = atomic_load_explicit(&w->run_done, memory_order_acquire);
	rr_status_t first = RR_OK;

	while (w->run_taken < done) {
		size_t i = (size_t) (w->run_taken & (APPLY_WRITER_RUNS - 1u));
		const apply_wrun_t *r = &w->runs[i];
		rr_status_t st = RR_OK;

		if (r->kind == APPLY_WRUN_RUN) {
			st = take_report(a, &r->run, &w->reports[i]);
		} else if (r->kind == APPLY_WRUN_SYNC) {
			take_sync(a, w, r, &w->reports[i]);
		}

		if (st != RR_OK && first == RR_OK) {
			RR_LOG_ERROR("a writer failed to write a partition run, status %d, apply stopped (log "
			             "index = %llu, topic_id = %u, partition = %u)",
			             (int) st, (unsigned long long) r->index, (unsigned) r->topic_id,
			             (unsigned) r->run.part);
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

		w->sync_bytes[i] = rr_segment_size_bytes(seg);
	}
}

/* Write every queued run of w and publish each report. The writer thread, or manual mode. */
static void exec_queued(apply_writer_t *w)
{
	uint64_t head = atomic_load_explicit(&w->run_head, memory_order_acquire);
	uint64_t done = atomic_load_explicit(&w->run_done, memory_order_acquire);

	for (uint64_t n = done; n < head; n++) {
		size_t i = (size_t) (n & (APPLY_WRITER_RUNS - 1u));
		const apply_wrun_t *r = &w->runs[i];

		if (r->kind == APPLY_WRUN_RUN) {
			rr_apply_writer_exec(w, r, &w->slots[r->slot_at % APPLY_WRITER_SLOTS], &w->reports[i]);
		} else {
			exec_barrier(w, r, &w->reports[i]);
		}

		atomic_store_explicit(&w->run_done, n + 1u, memory_order_release);
	}
}

/* Block until w publishes a report past the ones taken. The apply thread, w has runs queued. */
static void wait_report(apply_writer_t *w)
{
	if (rr_mutex_lock(&w->mu) != RR_OK) {
		return;
	}

	while (atomic_load_explicit(&w->run_done, memory_order_acquire) == w->run_taken) {
		if (rr_cond_wait(&w->cv, &w->mu) != RR_OK) {
			break;
		}
	}

	if (rr_mutex_unlock(&w->mu) != RR_OK) {
		RR_LOG_ERROR("cannot unlock a writer");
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

		bool stop = atomic_load(&w->stopping) &&
		            atomic_load_explicit(&w->run_head, memory_order_acquire) ==
		                atomic_load_explicit(&w->run_done, memory_order_acquire);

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
	}
}

/* Wait until w has room for a run of n slots, taking its reports; set slot_next to its start. */
static rr_status_t wait_space(rr_apply_t *a, apply_writer_t *w, size_t n)
{
	for (;;) {
		rr_status_t st = take_reports(a, w);

		if (st != RR_OK) {
			return st;
		}

		uint64_t at = w->slot_next % APPLY_WRITER_SLOTS;
		uint64_t pad = at + n > APPLY_WRITER_SLOTS ? APPLY_WRITER_SLOTS - at : 0;

		if (w->run_next - w->run_taken < APPLY_WRITER_RUNS &&
		    w->slot_next + pad + n - w->slot_free <= APPLY_WRITER_SLOTS) {
			w->slot_next += pad;
			return RR_OK;
		}

		w->full_waits++;

		uint64_t now = 0;

		if (rr_clock_monotonic_us(&now) == RR_OK && now - w->full_logged_us >= FULL_LOG_US) {
			RR_LOG_DEBUG("the apply waits on a full writer (group = %u, waits = %llu)",
			             (unsigned) w->env.group_id, (unsigned long long) w->full_waits);
			w->full_logged_us = now;
		}

		if (w->manual) {
			exec_queued(w);
		} else {
			wait_report(w);
		}
	}
}

/* Wait until every queued run of w is written, taking its reports. The first failure is returned.
 */
static rr_status_t drain_one(rr_apply_t *a, apply_writer_t *w)
{
	rr_status_t first = RR_OK;

	for (;;) {
		if (w->manual) {
			exec_queued(w);
		}

		rr_status_t st = take_reports(a, w);

		first = first == RR_OK ? st : first;

		if (w->run_taken == w->run_next) {
			return first;
		}

		wait_report(w);
	}
}

/* Copy the messages of a run out of a payload that does not outlive the entry. */
static rr_status_t copy_messages(apply_wrun_t *item, apply_slot_t *dst)
{
	size_t bytes = 0;

	for (size_t i = 0; i < item->run.count; i++) {
		bytes += RR_TXN_MSG_PREFIX_BYTES + dst[i].rec_bytes;
	}

	uint8_t *buf = rr_alloc(RR_MEM_TXN, bytes);

	if (buf == NULL) {
		return RR_ERR_NOMEM;
	}

	size_t at = 0;

	for (size_t i = 0; i < item->run.count; i++) {
		size_t n = RR_TXN_MSG_PREFIX_BYTES + dst[i].rec_bytes;

		memcpy(buf + at, item->run.payload + dst[i].pos, n);
		dst[i].pos = (uint32_t) at;
		at += n;
	}

	item->copy = buf;
	item->run.payload = buf;
	item->run.payload_len = bytes;
	return RR_OK;
}

rr_status_t rr_apply_writer_push(rr_apply_t *a, const apply_run_t *run, const apply_slot_t *slots,
                                 bool copy)
{
	apply_topic_t *t = &a->topics[run->topic_idx];
	apply_wreport_t rep = {
	    .topic_id = t->id, .part = run->part, .ticket = run->ticket, .first_seq = slots[0].seq};

	if (a->writer_count == 0) {
		apply_wenv_t env = {a->topic_ops.roll, a->topic_ops.ctx, a->writeback_bytes,
		                    a->ext_group_id};

		rep.status = rr_apply_run_exec(run, slots, &t->parts[run->part].seg, &t->def, a->views,
		                               a->segment_buf, &env, &rep.sealed, &rep.fresh);
		return take_report(a, run, &rep);
	}

	apply_writer_t *w = &a->writers[writer_of(a, t->id, run->part)];
	apply_wrun_t item = {.run = *run, .index = a->applied_index + 1u, .topic_id = t->id};

	/* Larger than the ring: written here while its writer is idle. */
	if (run->count > APPLY_WRITER_SLOTS) {
		rr_status_t st = drain_one(a, w);

		if (st != RR_OK) {
			return st;
		}

		rr_apply_writer_exec(w, &item, slots, &rep);
		return take_report(a, run, &rep);
	}

	rr_status_t st = wait_space(a, w, run->count);

	if (st != RR_OK) {
		return st;
	}

	apply_slot_t *dst = &w->slots[w->slot_next % APPLY_WRITER_SLOTS];

	memcpy(dst, slots, run->count * sizeof(*dst));

	if (copy) {
		st = copy_messages(&item, dst);

		if (st != RR_OK) {
			return st;
		}
	}

	item.slot_at = w->slot_next;
	w->slot_next += run->count;
	w->runs[w->run_next & (APPLY_WRITER_RUNS - 1u)] = item;
	w->run_next++;
	atomic_store_explicit(&w->run_head, w->run_next, memory_order_release);

	if (w->manual) {
		return RR_OK;
	}

	if (rr_mutex_lock(&w->mu) != RR_OK) {
		return RR_ERR_IO;
	}

	st = rr_cond_broadcast(&w->cv);

	rr_status_t un = rr_mutex_unlock(&w->mu);

	return st != RR_OK ? st : un;
}

rr_status_t rr_apply_writer_post(rr_apply_t *a, apply_wrun_kind_t kind, uint64_t generation)
{
	for (uint32_t i = 0; i < a->writer_count; i++) {
		apply_writer_t *w = &a->writers[i];
		rr_status_t st = wait_space(a, w, 0);

		if (st != RR_OK) {
			return st;
		}

		apply_wrun_t item = {.index = a->applied_index + 1u,
		                     .generation = generation,
		                     .slot_at = w->slot_next,
		                     .kind = (uint8_t) kind};

		w->runs[w->run_next & (APPLY_WRITER_RUNS - 1u)] = item;
		w->run_next++;
		atomic_store_explicit(&w->run_head, w->run_next, memory_order_release);

		if (w->manual) {
			continue;
		}

		if (rr_mutex_lock(&w->mu) != RR_OK) {
			return RR_ERR_IO;
		}

		st = rr_cond_broadcast(&w->cv);

		rr_status_t un = rr_mutex_unlock(&w->mu);

		if (st != RR_OK || un != RR_OK) {
			return st != RR_OK ? st : un;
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
	out->copy = r->copy;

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

void rr_apply_writer_table_remove(rr_apply_t *a, uint32_t topic_id)
{
	for (uint32_t wi = 0; wi < a->writer_count; wi++) {
		apply_writer_t *w = &a->writers[wi];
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
			continue;
		}

		memmove(&w->defs[def], &w->defs[def + 1], (w->def_count - def - 1) * sizeof(*w->defs));
		w->def_count--;

		for (size_t i = 0; i < w->part_count; i++) {
			if (w->parts[i].def_at > def) {
				w->parts[i].def_at--;
			}
		}
	}
}

rr_status_t rr_apply_writer_table_set(rr_apply_t *a, const apply_topic_t *t)
{
	if (a->writer_count == 0) {
		return RR_OK;
	}

	rr_apply_writer_table_remove(a, t->id);

	for (uint32_t wi = 0; wi < a->writer_count; wi++) {
		apply_writer_t *w = &a->writers[wi];
		size_t mine = 0;

		for (uint32_t p = 0; p < t->part_count; p++) {
			mine += writer_of(a, t->id, p) == wi ? 1u : 0u;
		}

		if (mine == 0) {
			continue;
		}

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

		if (w->part_cap > w->sync_cap) {
			uint64_t *bytes = rr_realloc(RR_MEM_TXN, w->sync_bytes, w->part_cap * sizeof(*bytes));

			if (bytes == NULL) {
				return RR_ERR_NOMEM;
			}

			w->sync_bytes = bytes;
			w->sync_cap = w->part_cap;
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

		if (t->has_def) {
			w->defs[w->def_count] = t->def;
		} else {
			memset(&w->defs[w->def_count], 0, sizeof(*w->defs));
			w->defs[w->def_count].topic_id = t->id;
		}

		size_t at = 0;

		while (at < w->part_count && w->parts[at].topic_id < t->id) {
			at++;
		}

		memmove(&w->parts[at + mine], &w->parts[at], (w->part_count - at) * sizeof(*w->parts));

		for (uint32_t p = 0; p < t->part_count; p++) {
			if (writer_of(a, t->id, p) == wi) {
				w->parts[at++] = (apply_wpart_t) {.topic_id = t->id,
				                                  .part = p,
				                                  .seg = t->parts[p].seg,
				                                  .def_at = (uint32_t) w->def_count};
			}
		}

		w->part_count += mine;
		w->def_count++;
	}

	return RR_OK;
}

/* Undo the parts of writer w that start made. */
static void writer_free(apply_writer_t *w)
{
	rr_free(w->runs);
	rr_free(w->reports);
	rr_free(w->slots);
	rr_free(w->parts);
	rr_free(w->sync_bytes);
	rr_free(w->defs);
	rr_free(w->segment_buf);
	rr_free(w->views);
	rr_cond_destroy(&w->cv);
	rr_mutex_destroy(&w->mu);
}

static rr_status_t writer_init(rr_apply_t *a, apply_writer_t *w,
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

	w->env =
	    (apply_wenv_t) {a->topic_ops.roll, a->topic_ops.ctx, a->writeback_bytes, a->ext_group_id};
	w->wake = cfg->wake;
	w->wake_ctx = cfg->ctx;
	w->manual = cfg->manual;
	return RR_OK;
}

rr_status_t rr_apply_writers_start(rr_apply_t *a, const rr_apply_writers_config_t *cfg)
{
	if (cfg->count == 0 || a->topic_ops.definitions_only) {
		return RR_OK;
	}

	if (a->writers != NULL) {
		return RR_ERR_INVALID;
	}

	a->writers = rr_zalloc(RR_MEM_TXN, cfg->count, sizeof(*a->writers));

	if (a->writers == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_status_t st = RR_OK;

	for (uint32_t i = 0; i < cfg->count && st == RR_OK; i++) {
		st = writer_init(a, &a->writers[i], cfg);

		if (st == RR_OK) {
			a->writer_count = i + 1u;
		}
	}

	for (size_t t = 0; t < a->topic_count && st == RR_OK; t++) {
		st = rr_apply_writer_table_set(a, &a->topics[t]);
	}

	for (uint32_t i = 0; i < a->writer_count && st == RR_OK && !cfg->manual; i++) {
		st = rr_thread_create(&a->writers[i].thread, writer_main, &a->writers[i]);
		a->writers[i].started = st == RR_OK;
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot start the writers of a group, status %d (group = %u, writer_threads "
		             "= %u)",
		             (int) st, (unsigned) a->ext_group_id, (unsigned) cfg->count);
		rr_apply_writers_stop(a);
		return st;
	}

	RR_LOG_DEBUG("writers started (group = %u, writers = %u%s)", (unsigned) a->ext_group_id,
	             (unsigned) cfg->count, cfg->manual ? ", manual" : "");
	return RR_OK;
}

rr_status_t rr_apply_writer_drain_part(rr_apply_t *a, uint32_t topic_id, uint32_t part)
{
	return a->writer_count == 0 ? RR_OK : drain_one(a, &a->writers[writer_of(a, topic_id, part)]);
}

rr_status_t rr_apply_writers_drain(rr_apply_t *a)
{
	rr_status_t first = RR_OK;

	for (uint32_t i = 0; i < a->writer_count; i++) {
		rr_status_t st = drain_one(a, &a->writers[i]);

		first = first == RR_OK ? st : first;
	}

	return first;
}

rr_status_t rr_apply_writers_poll(rr_apply_t *a)
{
	rr_status_t first = RR_OK;

	for (uint32_t i = 0; i < a->writer_count; i++) {
		rr_status_t st = take_reports(a, &a->writers[i]);

		first = first == RR_OK ? st : first;
	}

	return first;
}

void rr_apply_writers_stop(rr_apply_t *a)
{
	if (a == NULL || a->writers == NULL) {
		return;
	}

	if (rr_apply_writers_drain(a) != RR_OK) {
		RR_LOG_WARN("the writers of a group stop after a failed run (group = %u)",
		            (unsigned) a->ext_group_id);
	}

	for (uint32_t i = 0; i < a->writer_count; i++) {
		apply_writer_t *w = &a->writers[i];

		atomic_store(&w->stopping, true);

		if (w->started && rr_mutex_lock(&w->mu) == RR_OK) {
			rr_status_t st = rr_cond_broadcast(&w->cv);

			if (rr_mutex_unlock(&w->mu) != RR_OK || st != RR_OK) {
				RR_LOG_ERROR("cannot wake a writer to stop (group = %u)",
				             (unsigned) a->ext_group_id);
			}
		}

		if (w->started && rr_thread_join(&w->thread, NULL) != RR_OK) {
			RR_LOG_ERROR("cannot join a writer (group = %u)", (unsigned) a->ext_group_id);
		}

		writer_free(w);
	}

	rr_free(a->writers);
	a->writers = NULL;
	a->writer_count = 0;
}

uint64_t rr_apply_written_index(const rr_apply_t *a)
{
	uint64_t written = a->applied_index;

	for (uint32_t i = 0; i < a->writer_count; i++) {
		const apply_writer_t *w = &a->writers[i];
		uint64_t done = atomic_load_explicit(&w->run_done, memory_order_acquire);

		if (done < w->run_next) {
			uint64_t index = w->runs[done & (APPLY_WRITER_RUNS - 1u)].index - 1u;

			written = index < written ? index : written;
		}
	}

	return written;
}
