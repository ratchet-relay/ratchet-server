/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_TXN_WRITER_INTERNAL_H
#define RR_TXN_WRITER_INTERNAL_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/macros.h"
#include "ratchet/format/detach_payload.h"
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
	APPLY_WRUN_SYNC,         /* sync every partition of the writer and note its size */
	APPLY_WRUN_WRITEBACK,    /* start the writeback of every partition of the writer */
	APPLY_WRUN_TABLE_ADD,    /* put the partitions of a new topic in the table */
	APPLY_WRUN_TABLE_DEF,    /* give a topic of the table another definition; its handles stay */
	APPLY_WRUN_TABLE_REMOVE, /* take a topic out of the table; its handles are not touched */
	APPLY_WRUN_DETACH,       /* no work: its report says the writer passed the entry */
} apply_wrun_kind_t;

/* A partition of a writer. */
typedef struct apply_wpart {
	uint32_t topic_id;
	uint32_t part;
	rr_segment_t *seg;
	uint32_t def_at; /* its topic in defs */
} apply_wpart_t;

/* A TABLE_ADD or TABLE_DEF: the definition, and for an add the partitions of this writer. */
typedef struct apply_wtable {
	rr_topic_def_t def;
	size_t count;
	apply_wpart_t parts[];
} apply_wtable_t;

typedef struct apply_wsize {
	uint32_t topic_id;
	uint32_t part;
	uint64_t bytes;
} apply_wsize_t;

/* A SYNC: the size of each partition of the writer, in the order of its table. */
typedef struct apply_wsizes {
	size_t count;
	apply_wsize_t at[];
} apply_wsizes_t;

/* A run queued to a writer. The apply thread writes it, the writer only reads it. */
typedef struct apply_wrun {
	apply_run_t run;     /* count 0 for a barrier */
	uint64_t index;      /* the log index of its entry; a barrier: the applied index + 1 */
	uint64_t generation; /* a SYNC: the checkpoint it belongs to */
	uint64_t slot_at;    /* its first slot, counted from the start; contiguous in the ring */
	union {
		apply_prepared_buf_t *shared; /* a RUN: the decision's payload, a reference */
		apply_wtable_t *table;        /* a TABLE_ADD or TABLE_DEF */
		apply_wsizes_t *sizes;        /* a SYNC: the writer fills it */
	} own;                            /* freed by the apply thread at the report */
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
	rr_status_t status;
} apply_wreport_t;

/* A run or barrier that waits on the apply thread, in order, for a stalled or busy writer. */
typedef struct apply_wspill {
	apply_wrun_t item;   /* slot_at is set when it moves into the ring */
	apply_slot_t *slots; /* item.run.count slots, owned */
	uint64_t bytes;      /* counted in backlog_used until it moves, 0 for none */
} apply_wspill_t;

/*
 * One writer of a group. The writer thread owns its table (parts, defs), the handles in it and its
 * scratch; table items in the ring change the table. The apply thread owns the fields marked so;
 * the rings hand runs over with run_head and reports with run_done.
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
	bool parking;            /* apply thread: runs wait in the spill for a busy writer */
	bool at_limit;           /* apply thread: a wait at backlog_limit was logged */
	apply_wspill_t *spill;   /* apply thread: spill[spill_head .. spill_count) wait for the ring */
	size_t spill_head;
	size_t spill_count;
	size_t spill_cap;
	apply_wrun_t *runs;       /* APPLY_WRITER_RUNS */
	apply_wreport_t *reports; /* APPLY_WRITER_RUNS, one per run */
	apply_slot_t *slots;      /* APPLY_WRITER_SLOTS */
	apply_wpart_t *parts;     /* sorted by topic_id, then part */
	size_t part_count;
	size_t part_cap;
	rr_topic_def_t *defs; /* the settings that an alter changes are stale here: none is read */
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
 * no writers. While the writer's rings are full the run waits on the apply thread if the backlog
 * has room, else the call waits, taking the writer's reports. shared: the payload is that buffer,
 * which a queued run takes a reference of; NULL: it outlives the run. Apply thread only.
 */
rr_status_t rr_apply_writer_push(apply_store_t *s, const apply_run_t *run,
                                 const apply_slot_t *slots, apply_prepared_buf_t *shared);

/* rr_apply_writers_poll on the thread that stores. */
rr_status_t rr_apply_writer_poll(apply_store_t *s);

/* rr_apply_writers_drain on the thread that stores. */
rr_status_t rr_apply_writer_drain(apply_store_t *s);

/* rr_apply_written_index as the thread that stores computes it. */
uint64_t rr_apply_writer_written(const apply_store_t *s);

/* Write one run on the writer w and fill its report. The writer thread, or the caller drained. */
void rr_apply_writer_exec(apply_writer_t *w, const apply_wrun_t *r, const apply_slot_t *slots,
                          apply_wreport_t *out);

/*
 * Queue a SYNC or WRITEBACK behind every queued run of each writer; a SYNC belongs to the
 * checkpoint generation and counts an ack of s->ckpt per writer. Waits while a ring is full. Apply
 * thread only.
 */
rr_status_t rr_apply_writer_post(apply_store_t *s, apply_wrun_kind_t kind, uint64_t generation);

/* Start the writeback of every partition: on the writers, or here with none. */
rr_status_t rr_apply_store_writeback(apply_store_t *s);

/* Queue a new topic to its writers' tables, behind their queued runs. Apply thread only. */
rr_status_t rr_apply_writer_table_add(apply_store_t *s, const apply_store_topic_t *t);

/* Queue the definition of a topic to its writers, behind their queued runs. Apply thread only. */
rr_status_t rr_apply_writer_table_def(apply_store_t *s, const apply_store_topic_t *t);

/*
 * Queue the removal of a topic, still in the apply's table, from its writers' tables. Apply thread
 * only. A failure breaks the apply: a writer could keep handles that the caller closes.
 */
rr_status_t rr_apply_writer_table_remove(apply_store_t *s, uint32_t topic_id);

/*
 * Queue the removal of t, still in the apply's table and dropped by the entry at index, from its
 * writers' tables; drop_files runs once each of them passed it. Apply thread only. A failure breaks
 * the apply.
 */
rr_status_t rr_apply_writer_drop(apply_store_t *s, const apply_store_topic_t *t, uint64_t index);

/*
 * Delete the files below the floors of d once every writer of a partition with a floor passed the
 * entry at index; at once with no writers. Apply thread only.
 */
rr_status_t rr_apply_writer_detach(apply_store_t *s, const rr_detach_t *d, uint64_t index);

#endif
