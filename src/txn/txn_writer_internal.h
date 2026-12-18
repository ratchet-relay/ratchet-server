/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_TXN_WRITER_INTERNAL_H
#define RR_TXN_WRITER_INTERNAL_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/macros.h"
#include "ratchet/platform/cond.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/platform/thread.h"
#include "txn_apply_internal.h"

/* A guess, measured at W5: runs one writer may have queued, about 100 B each. */
#define APPLY_WRITER_RUNS 4096u

/* A guess, measured at W5: messages one writer may have queued, 768 KB of apply_slot_t. */
#define APPLY_WRITER_SLOTS 32768u

_Static_assert((APPLY_WRITER_RUNS & (APPLY_WRITER_RUNS - 1u)) == 0, "a power of two");

typedef enum apply_wrun_kind {
	APPLY_WRUN_RUN,
	APPLY_WRUN_SYNC,      /* sync every partition of the writer and note its size */
	APPLY_WRUN_WRITEBACK, /* start the writeback of every partition of the writer */
} apply_wrun_kind_t;

/* A run queued to a writer. The apply thread writes it, the writer only reads it. */
typedef struct apply_wrun {
	apply_run_t run;     /* count 0 for a barrier */
	uint64_t index;      /* the log index of its entry; a barrier: the applied index + 1 */
	uint64_t generation; /* a SYNC: the checkpoint it belongs to */
	uint64_t slot_at;    /* its first slot, counted from the start; contiguous in the ring */
	uint8_t *copy; /* the payload when it is a copy, freed by the apply thread at the report */
	uint32_t topic_id;
	uint8_t kind; /* apply_wrun_kind_t */
} apply_wrun_t;

/* The writer's answer for the run at the same position. */
typedef struct apply_wreport {
	uint32_t topic_id;
	uint32_t part;
	uint64_t ticket;
	uint64_t first_seq;
	rr_segment_t *sealed; /* the file a roll closed, NULL for none */
	rr_segment_t *fresh;  /* the file the roll made */
	uint8_t *copy;
	rr_status_t status;
} apply_wreport_t;

/* A run or barrier that did not fit a stalled writer: it waits on the apply thread, in order. */
typedef struct apply_wspill {
	apply_wrun_t item;   /* slot_at is set when it moves into the ring */
	apply_slot_t *slots; /* item.run.count slots, owned */
} apply_wspill_t;

/* A partition of a writer. */
typedef struct apply_wpart {
	uint32_t topic_id;
	uint32_t part;
	rr_segment_t *seg;
	uint32_t def_at; /* its topic in defs */
} apply_wpart_t;

/*
 * One writer of a group. The writer thread owns the handles in parts and its scratch. The table
 * (parts, defs) changes only on the apply thread while the writer is drained. The apply thread
 * owns the fields marked so; the rings hand runs over with run_head and reports with run_done.
 */
struct apply_writer {
	/* rr_alloc gives 16-byte alignment only: padding, not _Alignas, keeps the two lines apart. */
	_Atomic uint64_t run_head; /* runs queued: the apply thread stores, release */
	uint8_t pad_head[RR_CACHELINE];
	_Atomic uint64_t run_done; /* runs reported: the writer stores, release */
	uint8_t pad_done[RR_CACHELINE];
	uint64_t run_next;       /* apply thread: runs queued */
	uint64_t run_taken;      /* apply thread: reports taken */
	uint64_t slot_next;      /* apply thread: slots used */
	uint64_t slot_free;      /* apply thread: slots below are free */
	uint64_t full_waits;     /* apply thread: waits on a full ring */
	uint64_t full_logged_us; /* apply thread */
	apply_wspill_t *spill;   /* apply thread: spill[spill_head .. spill_count) wait for the ring */
	size_t spill_head;
	size_t spill_count;
	size_t spill_cap;
	apply_wrun_t *runs;       /* APPLY_WRITER_RUNS */
	apply_wreport_t *reports; /* APPLY_WRITER_RUNS, one per run */
	apply_slot_t *slots;      /* APPLY_WRITER_SLOTS */
	apply_wpart_t *parts;     /* sorted by topic_id, then part */
	uint64_t *sync_bytes;     /* a SYNC: the size of each of parts; the writer writes it */
	size_t sync_cap;
	size_t part_count;
	size_t part_cap;
	rr_topic_def_t *defs;
	size_t def_count;
	size_t def_cap;
	uint8_t *segment_buf; /* RR_SEGMENT_BUF_BYTES */
	rr_message_view_t *views;
	size_t view_cap;
	apply_wenv_t env;
	/* The writer stores stall_since_us, then stall_st with release; RR_OK when not stalled. */
	_Atomic int stall_st;
	_Atomic uint64_t stall_since_us;
	uint64_t tried_us;         /* the writer: the last try of the stalled run */
	rr_segment_t *kept_sealed; /* the writer: a roll the stalled run made, NULL for none */
	rr_segment_t *kept_fresh;
	void (*wake)(void *ctx);
	void *wake_ctx;
	rr_mutex_t mu;
	rr_cond_t cv; /* run_head or run_done moved, or stopping */
	rr_thread_t thread;
	_Atomic bool stopping;
	bool manual;
	bool started;
};

/*
 * Queue a run whose slots are slots[0 .. run->count) on its writer, or write it here when there are
 * no writers. Waits while the writer's rings are full, taking its reports. copy: the payload does
 * not outlive the call. Apply thread only.
 */
rr_status_t rr_apply_writer_push(rr_apply_t *a, const apply_run_t *run, const apply_slot_t *slots,
                                 bool copy);

/* Write one run on the writer w and fill its report. The writer thread, or the caller drained. */
void rr_apply_writer_exec(apply_writer_t *w, const apply_wrun_t *r, const apply_slot_t *slots,
                          apply_wreport_t *out);

/*
 * Queue a SYNC or WRITEBACK behind every queued run of each writer; a SYNC belongs to the
 * checkpoint generation. Waits while a ring is full. Apply thread only.
 */
rr_status_t rr_apply_writer_post(rr_apply_t *a, apply_wrun_kind_t kind, uint64_t generation);

/* Put the partitions of a topic in its writers' tables. Apply thread, writers drained. */
rr_status_t rr_apply_writer_table_set(rr_apply_t *a, const apply_topic_t *t);

/* Take a topic out of its writers' tables. Apply thread, writers drained. */
void rr_apply_writer_table_remove(rr_apply_t *a, uint32_t topic_id);

#endif
