/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_TXN_STORE_INTERNAL_H
#define RR_TXN_STORE_INTERNAL_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/macros.h"
#include "ratchet/format/txn_payload.h"
#include "ratchet/platform/cond.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/platform/thread.h"
#include "ratchet/txn/apply.h"
#include "ratchet/txn/topic_marks.h"

typedef struct apply_store_part {
	rr_segment_t *seg;
	uint64_t next_offset;
	uint64_t file_bytes; /* the open file once every run made is written. Topics with a def only */
	uint64_t file_next;  /* the offset after its last message, the same */
} apply_store_part_t;

/* An entry whose messages of one topic become visible once its runs are written. */
typedef struct apply_visible {
	uint64_t end_seq;
	uint32_t runs; /* runs not yet written */
} apply_visible_t;

/* A topic as the store half of the apply sees it: its files and what is visible of them. */
typedef struct apply_store_topic {
	uint32_t id;
	uint32_t part_count;
	uint64_t next_seq;       /* the sequence of the next message stored */
	rr_topic_marks_t *marks; /* visible is the end of the last entry whose runs are all written */
	apply_store_part_t *parts;
	bool has_def;
	rr_topic_def_t def;   /* valid when has_def */
	apply_visible_t *vis; /* entries not yet visible, in commit order, a ring of vis_cap */
	uint64_t vis_ticket;  /* the ticket of the oldest entry */
	uint32_t vis_head;
	uint32_t vis_count;
	uint32_t vis_cap;
} apply_store_topic_t;

/* One message of the entry being applied. Sorted so each partition's messages are contiguous. */
typedef struct apply_slot {
	uint32_t topic_idx;
	uint32_t part;
	uint64_t seq;
	uint32_t pos;       /* start of the message in the entry payload */
	uint32_t rec_bytes; /* size of its segment record */
} apply_slot_t;

_Static_assert(RR_TXN_ENTRY_MAX_BYTES <= UINT32_MAX, "a payload position fits in a slot");

/* The messages of one partition of one entry, to append to the open file of the partition. */
typedef struct apply_run {
	const uint8_t *payload;
	size_t payload_len;
	size_t count;
	uint64_t commit_ts_us;
	uint64_t base;      /* the offset of the first message */
	uint64_t end_bytes; /* the file size after the run, 0 for a topic that never rolls */
	uint64_t ticket;    /* the entry of the topic that the run makes visible */
	uint32_t topic_idx;
	uint32_t part;
	bool roll;          /* start a new file before the append */
	uint8_t group_role; /* RR_EXT_ROLE_* for the after_roll hook */
} apply_run_t;

/* What the append of a run needs besides the run: copied into each writer, so it reads no apply. */
typedef struct apply_wenv {
	rr_status_t (*roll)(void *ctx, const rr_topic_def_t *def, uint32_t part, rr_segment_t *old,
	                    rr_segment_t **fresh);
	void *ctx;
	uint64_t writeback_bytes; /* 0 is off */
	uint32_t group_id;
	rr_status_t (*now)(uint64_t *us); /* the clock of the retry of a stalled run */
#ifdef RR_TEST_HOOKS
	rr_status_t (*test_fail)(void *ctx);       /* the status a run fails with before it writes */
	rr_status_t (*test_table_fail)(void *ctx); /* the status a table addition fails with */
	void *test_ctx;
#endif
} apply_wenv_t;

typedef struct apply_writer apply_writer_t;

/*
 * A checkpoint: the decide half captures its state at index, the store half adds the next offsets
 * and the synced sizes at the same index. With a store thread it goes to the store in a CHECKPOINT
 * directive and comes back in a CKPT note; the Raft thread frees it.
 */
typedef struct apply_ckpt {
	rr_meta_t cap;       /* the state at index; active bytes come from the acks */
	uint64_t index;      /* the applied index at the begin */
	uint64_t generation; /* the store's count of syncs: an ack of an earlier one is ignored */
	uint32_t acks_left;
	rr_status_t status; /* the first failed sync */
	bool done;          /* the store half: every size is in */
	bool saved;         /* the store's save returned RR_OK: read after the CKPT note */
	bool returned;      /* the Raft thread: its CKPT note came */
} apply_ckpt_t;

/* The PREPARE payload of a COMMIT decision, shared by the runs that read it. */
typedef struct apply_prepared_buf {
	uint32_t refs; /* the store's own and one per queued run. Store thread only */
	uint8_t data[];
} apply_prepared_buf_t;

/* Drop a reference of b. NULL is a no-op. */
void rr_apply_prepared_buf_release(apply_prepared_buf_t *b);

/* A DETACH whose files wait until each writer of a partition with a floor passed the entry. */
typedef struct apply_detach {
	uint64_t index; /* the entry */
	uint32_t topic_id;
	uint32_t acks_left;
	uint32_t part_count;
	uint64_t floors[]; /* part_count values, 0 deletes nothing */
} apply_detach_t;

/* A drop whose files wait until each writer of the topic passed the entry. */
typedef struct apply_drop {
	uint64_t index; /* the entry */
	uint32_t topic_id;
	uint32_t acks_left;
	rr_topic_def_t def;
} apply_drop_t;

#define APPLY_VERDICT_IGNORED 1u       /* the entry changes nothing */
#define APPLY_VERDICT_HAS_DROPS 2u     /* a message of the entry is a duplicate */
#define APPLY_VERDICT_SETTINGS_ONLY 4u /* a TOPIC_ATTACH that gives a topic other settings */

/* A guess, not measured: the messages of an entry whose duplicates need no allocation. */
#define APPLY_VERDICT_INLINE_BITS 64u

/* What the decide half tells the store half about one entry. All zero: the store needs nothing. */
typedef struct apply_verdict {
	uint64_t index;       /* the entry */
	uint64_t inline_bits; /* bit i: message i is a duplicate, for msg_count up to the inline bits */
	uint64_t *bitmap;     /* the same for a larger entry. Owned */
	rr_segment_t **segments; /* of the topic the entry adds: a handle per partition. Owned array */
	rr_topic_marks_t *marks; /* of the topic the entry adds. A reference */
	uint32_t prepare_len;    /* the PREPARE payload of a COMMIT decision */
	uint32_t msg_count;      /* the messages the bitmap covers, set with the first duplicate */
	uint8_t flags;           /* APPLY_VERDICT_* */
} apply_verdict_t;

/* Mark message ordinal of an entry of v->msg_count messages as a duplicate. */
rr_status_t rr_apply_verdict_drop(apply_verdict_t *v, uint32_t ordinal);

/* True when message ordinal, below v->msg_count, is a duplicate. */
bool rr_apply_verdict_dropped(const apply_verdict_t *v, uint32_t ordinal);

/* Free what the verdict owns and clear it. */
void rr_apply_verdict_free(apply_verdict_t *v);

/* True when the verdict tells the store nothing: no directive is needed for its entry. */
bool rr_apply_verdict_empty(const apply_verdict_t *v);

/* A guess, not measured: entries the Raft thread may queue to the store, 32 B each. */
#define APPLY_STORE_RING 4096u

/* A guess, not measured; S7 revisits. The first size of a buffer of entries read from the log. */
#define APPLY_COLD_BUF_BYTES (4u * 1024u * 1024u)

/* A guess, not measured; S7 revisits. The buffers of a store that reads entries from the log. */
/* COLD_BIG_PUBLISHES in tests/server/test_server_client.c must publish more than both hold. */
#define APPLY_COLD_BUFS 2u

/* The least time between two behind lines, or from the last skip to a caught-up line: 1 s. */
#define APPLY_COLD_LOG_US 1000000ull

/* A guess, not measured: notes the store may queue to the Raft thread, 40 B each. */
#define APPLY_STORE_NOTES 1024u

_Static_assert((APPLY_STORE_NOTES & (APPLY_STORE_NOTES - 1u)) == 0, "a power of two");

/* An entry the decide half passed to the store. */
typedef struct apply_sentry {
	uint64_t index;
	uint64_t term;
	const uint8_t *payload; /* in the consensus window until the written index passes it */
	uint32_t payload_len;
	uint8_t kind;
	uint8_t group_role; /* RR_EXT_ROLE_* as of the decide */
} apply_sentry_t;

/* Entries the store read from the log, back to back. Queued runs read them until written. */
typedef struct apply_cold_buf {
	uint8_t *data; /* NULL until the store first reads into it */
	size_t cap;
	size_t used;    /* 0: it holds no entry */
	uint64_t first; /* the entries it holds, valid when used is not 0 */
	uint64_t last;
} apply_cold_buf_t;

typedef enum apply_direct_kind {
	APPLY_DIRECT_VERDICT,    /* the verdict of the entry at index */
	APPLY_DIRECT_CHECKPOINT, /* the store half of ckpt, once the store stored index */
	APPLY_DIRECT_WRITEBACK,  /* start the writeback of every partition, the same */
} apply_direct_kind_t;

/* What the Raft thread tells the store besides the entries, in log order. The store frees it. */
typedef struct apply_directive {
	_Atomic(struct apply_directive *) next; /* the Raft thread stores, release */
	uint64_t index;
	apply_verdict_t verdict; /* a VERDICT, owned */
	apply_ckpt_t *ckpt;      /* a CHECKPOINT; the CKPT note gives it back */
	uint8_t kind;            /* apply_direct_kind_t */
	uint8_t group_role;      /* a VERDICT: RR_EXT_ROLE_* as of the decide */
} apply_directive_t;

typedef enum apply_note_kind {
	APPLY_NOTE_ROLLED, /* a partition rolled: rolled and seal ids on the Raft thread */
	APPLY_NOTE_DETACH, /* the writers passed a DETACH entry: own is the apply_detach_t or NULL */
	APPLY_NOTE_DROP,   /* the writers passed a drop: own is the apply_drop_t */
	APPLY_NOTE_CKPT,   /* the store half of own, the apply_ckpt_t, is done */
} apply_note_kind_t;

/* What the store tells the Raft thread, in order. */
typedef struct apply_note {
	union {
		struct {
			rr_segment_t *sealed;
			rr_segment_t *fresh;
		} roll;
		void *own; /* the Raft thread frees it */
	} u;
	uint64_t first_seq; /* a ROLLED: the first sequence of the fresh file */
	uint32_t topic_id;
	uint32_t part;
	uint8_t kind; /* apply_note_kind_t */
} apply_note_t;

/* The store half of an apply: the segment files of its topics, the runs and their writers. */
typedef struct apply_store {
	rr_apply_t *owner;           /* told of each sealed file, see rr_apply_note_sealed */
	apply_store_topic_t *topics; /* sorted by id */
	size_t topic_count;
	rr_apply_topic_ops_t topic_ops;
	rr_apply_log_ops_t log_ops;
	uint64_t applied_index;         /* the last entry stored */
	_Atomic uint64_t visible_epoch; /* counts the publishes of a visible sequence, release */
	uint32_t group_id;
	uint8_t role; /* RR_EXT_ROLE_* of this node in group_id, for the after_roll hook */
	/* A run or table change failed, or the writers stopped with items queued: no more is stored. */
	bool failed;
	bool gave_up; /* the store thread: told to stop, it left the entry after the stored one */
	apply_slot_t *slots;
	rr_message_view_t *views;
	size_t scratch_cap;               /* messages that slots and views can hold */
	uint8_t *segment_buf;             /* see rr_apply_create; the store thread has its own */
	uint8_t *own_segment_buf;         /* the store thread's, NULL for none */
	_Atomic uint64_t writeback_bytes; /* 0 is off. Any thread stores, release */
	apply_writer_t *writers;          /* NULL: runs are written inline */
	uint32_t writer_count;
	apply_detach_t **detaches; /* oldest first */
	size_t detach_count;
	size_t detach_cap;
	apply_drop_t *drops; /* oldest first */
	size_t drop_count;
	size_t drop_cap;
#ifdef RR_TEST_HOOKS
	rr_status_t (*test_fail)(void *ctx); /* rr_apply_writers_config_t.test_fail, also inline */
	void *test_ctx;
#endif
	apply_ckpt_t *ckpt;  /* the checkpoint whose SYNC acks are out, NULL for none */
	uint64_t ckpt_count; /* counts the checkpoints synced */

	/*
	 * The store thread (rr_apply_store_start). running and manual are set before it starts and
	 * after it stops. The Raft thread owns decided, dir_tail and the fields marked Raft, the store
	 * the rest of the fields that are not atomic; the rings hand entries and notes over.
	 */
	bool running;
	bool manual; /* no thread: the Raft thread runs the store step */
	_Atomic bool stopping;
	_Atomic bool
	    no_cold; /* a settle ran: the store leaves the entries it would read from the log */
	uint32_t ring_mask;
	apply_sentry_t *ring;
	rr_apply_cold_read_fn
	    cold_read; /* rr_apply_store_config_t.cold_read. NULL: a full ring waits */
	void *cold_ctx;
	rr_status_t (*now)(uint64_t *us); /* rr_apply_store_config_t.now, never NULL once started */
	uint8_t pad_decided[RR_CACHELINE];
	_Atomic uint64_t decided; /* the last entry decided, in the ring or not: Raft stores, release */
	bool cold;         /* Raft: an entry skipped the ring and the store has not caught up since */
	bool behind;       /* Raft: a settle left decided entries not stored */
	bool cold_told;    /* Raft: a behind line was printed, a caught-up line is owed */
	uint8_t role_told; /* Raft: the role of the last entry, UINT8_MAX before the first */
	uint64_t cold_logged_us;    /* Raft: the time of the last behind line, valid when cold_told */
	uint64_t cold_started_us;   /* Raft: the time of the last skip that began, the same */
	uint64_t cold_log_episodes; /* Raft: such skips since the last behind line */
	uint64_t cold_log_entries;  /* Raft: entries that skipped the ring since then */
	uint8_t pad_stored[RR_CACHELINE];
	_Atomic uint64_t stored;    /* the last entry stored: the store stores, release */
	_Atomic uint64_t written;   /* the last entry whose runs are written: the store, release */
	_Atomic int fail_st;        /* RR_OK until the store failed: the store, release */
	_Atomic uint64_t kicks;     /* counts the wakes of the store; changed under mu */
	_Atomic uint64_t drain_req; /* counts the drains asked: Raft stores */
	_Atomic uint64_t drained;   /* the last drain done: the store stores, release */
	uint8_t pad_notes[RR_CACHELINE];
	_Atomic uint64_t note_head; /* notes posted: the store stores, release */
	uint8_t pad_note_tail[RR_CACHELINE];
	_Atomic uint64_t note_tail; /* notes taken: the Raft thread stores, release */
	uint8_t pad_end[RR_CACHELINE];
	apply_cold_buf_t
	    cold_bufs[APPLY_COLD_BUFS]; /* the store: freed at a catch-up or with the apply */
	uint32_t cold_cur;              /* the store: the buffer it reads into */
	bool cold_open;                 /* the store: the last entry it stored came from the log */
	bool cold_nomem;                /* the store: it has no memory for the entry it must read */
	uint64_t cold_nomem_us; /* the store: the time of the last line that said so, when cold_nomem */
	_Atomic uint64_t cold_entries;  /* entries read from the log: the store, relaxed */
	_Atomic uint64_t cold_episodes; /* runs of such entries: the store, relaxed */
	rr_status_t drain_st;           /* the drain's status, read after drained */
	rr_status_t fail_first;         /* the store: the first failure */
	apply_note_t *notes;            /* APPLY_STORE_NOTES */
	apply_directive_t *dir_head;    /* the store: the last directive taken, a stub */
	apply_directive_t *dir_tail;    /* the Raft thread: the last directive appended */
	uint64_t woke_epoch;            /* the store: the visible epoch when it last woke the server */
	bool woke_notes;                /* the store: notes were posted since it last woke the server */
	void (*wake)(void *ctx);        /* rr_apply_store_config_t.wake */
	void *wake_ctx;
	rr_apply_checkpoint_save_fn save; /* rr_apply_store_config_t.save, kept after the stop */
	void *save_ctx;
#ifdef RR_TEST_HOOKS
	void (*test_step)(void *ctx, int where); /* rr_apply_store_config_t.test_step, wake_ctx */
#endif
	void (*writer_wake)(void *ctx); /* the writers' wake before the store started */
	void *writer_wake_ctx;
	rr_mutex_t mu;
	rr_cond_t cv;      /* the store waits: kicks moved or stopping */
	rr_cond_t raft_cv; /* the Raft thread waits: the store stored, drained, failed or needs room */
	rr_thread_t thread;
} apply_store_t;

/* Index of the topic in s->topics, or SIZE_MAX. */
size_t rr_apply_store_find(const apply_store_t *s, uint32_t topic_id);

/* Add the files of a topic that is not in the table. Takes a reference of marks. */
rr_status_t rr_apply_store_add_topic(apply_store_t *s, const rr_apply_topic_t *t,
                                     rr_topic_marks_t *marks, bool files);

/*
 * Take the topic, dropped by the entry at index, from the writers and the table. Its files go once
 * the writers passed the entry, at once with no writers. Its handles are not closed here.
 */
rr_status_t rr_apply_store_remove_topic(apply_store_t *s, uint32_t topic_id, uint64_t index);

/*
 * Store what the entry after the last one stored needs stored: runs to the writers, the table
 * change of a topic entry. v is what the decide half said of the entry. A failure stops the store.
 */
rr_status_t rr_apply_store_entry(apply_store_t *s, const rr_txlog_entry_t *e,
                                 const apply_verdict_t *v);

/* Give a topic of the table another definition. */
void rr_apply_store_set_def(apply_store_t *s, const rr_topic_def_t *def);

/*
 * The Raft thread hands the entry e that it decided, with what v says of it, to the store. v's
 * memory goes with it. *kept: the entry is in the ring, so the store reads e's payload until the
 * written index passes it. With a cold read, an entry that finds the ring full or comes with
 * may_keep false skips the ring, as does every entry after it until the store has caught up: the
 * store reads those from the log. Without one the push waits while the ring is full.
 */
rr_status_t rr_apply_store_push(apply_store_t *s, const rr_txlog_entry_t *e, apply_verdict_t *v,
                                uint8_t group_role, bool may_keep, bool *kept);

/*
 * The store reads the entry at index, the one after the last it stored, from the log into a cold
 * buffer: out->payload points there until the written index passes the entry. *wait: every buffer
 * holds entries not yet written, nothing was read. RR_ERR_NOMEM: no memory for a buffer of *need
 * bytes, to try again. Any other failure is the cold read's.
 */
rr_status_t rr_apply_store_cold_next(apply_store_t *s, uint64_t index, rr_txlog_entry_t *out,
                                     bool *wait, size_t *need);

/* Free the cold buffers. Only once no queued run reads them: a catch-up, or the apply's end. */
void rr_apply_store_cold_free(apply_store_t *s);

/* The Raft thread appends d, which the store frees, behind the directives before it. */
void rr_apply_store_direct(apply_store_t *s, apply_directive_t *d);

/*
 * The store tells the Raft thread n, and waits while the notes ring is full; in manual mode the
 * caller takes the notes instead.
 */
void rr_apply_store_note(apply_store_t *s, const apply_note_t *n);

/*
 * Store every entry in the ring, run due directives, take the writers' reports and publish what
 * moved. wait: block until something is to do or the store stops (the thread); else return when
 * nothing is left (manual mode).
 */
void rr_apply_store_run(apply_store_t *s, bool wait);

/* Wake the store thread: work for it, or room in the notes ring. Any thread. */
void rr_apply_store_kick(apply_store_t *s);

/* The store thread, waiting on a stalled writer inside an entry: answer a pending drain with st. */
void rr_apply_store_answer_stalled(apply_store_t *s, rr_status_t st);

/* The store thread publishes the written index: a note posted after it is taken with it. */
void rr_apply_store_written(apply_store_t *s);

/* The Raft thread takes the notes in: the first failure of a callback is returned. */
rr_status_t rr_apply_store_take_notes(rr_apply_t *a);

/* The store half of a checkpoint at the stored index: offsets, then the sizes from the sync. */
void rr_apply_store_ckpt(apply_store_t *s, apply_ckpt_t *ck);

/* The sizes of ck are all in: give it back to the Raft thread, or mark it done inline. */
void rr_apply_store_ckpt_done(apply_store_t *s, apply_ckpt_t *ck);

/* Free a checkpoint. NULL is a no-op. */
void rr_apply_ckpt_free(apply_ckpt_t *ck);

/* Free every topic of the table. */
void rr_apply_store_free(apply_store_t *s);

/* RR_ERR_NOMEM when the memory limit is hit. */
rr_status_t rr_apply_store_scratch_reserve(apply_store_t *s, size_t count);

/*
 * Make the run of the slots first to end of s->slots, which share a topic and a partition. Decides
 * the roll from the projected file size.
 */
void rr_apply_run_make(apply_store_t *s, const uint8_t *payload, size_t len, uint64_t commit_ts_us,
                       size_t first, size_t end, uint64_t ticket, apply_run_t *run);

/*
 * Append a run to the partition file *seg, skipping the messages the file already holds. A roll
 * puts the new file in *seg and in *fresh and the old one in *sealed (NULL for none, also on an
 * error): the caller hands it to rr_apply_note_sealed. views holds run->count messages.
 * RR_ERR_CORRUPT when the file does not have the projected size.
 */
rr_status_t rr_apply_run_exec(const apply_run_t *run, const apply_slot_t *slots, rr_segment_t **seg,
                              const rr_topic_def_t *def, rr_message_view_t *views,
                              uint8_t *segment_buf, const apply_wenv_t *env, rr_segment_t **sealed,
                              rr_segment_t **fresh);

/* Add an entry of the topic that becomes visible at end_seq after runs reports. */
rr_status_t rr_apply_visible_open(apply_store_topic_t *t, uint64_t end_seq, uint32_t runs,
                                  uint64_t *ticket);

/* One run of the entry ticket is written: publish every entry at the front whose runs are. */
void rr_apply_visible_done(apply_store_t *s, apply_store_topic_t *t, uint64_t ticket);

#endif
