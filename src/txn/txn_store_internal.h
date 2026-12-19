/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_TXN_STORE_INTERNAL_H
#define RR_TXN_STORE_INTERNAL_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/format/txn_payload.h"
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
	rr_status_t (*test_fail)(void *ctx); /* the status a run fails with before it writes */
	void *test_ctx;
#endif
} apply_wenv_t;

typedef struct apply_writer apply_writer_t;

/* A checkpoint whose SYNC barriers are out. Apply thread only. */
typedef struct apply_ckpt {
	rr_meta_t cap;       /* the state at index; active bytes come from the acks */
	uint64_t index;      /* the applied index at the begin */
	uint64_t generation; /* counts begins: an ack of an earlier one is ignored */
	uint32_t acks_left;
	rr_status_t status; /* the first failed sync */
	bool pending;
} apply_ckpt_t;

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

/* The store half of an apply: the segment files of its topics, the runs and their writers. */
typedef struct apply_store {
	rr_apply_t *owner;           /* told of each sealed file, see rr_apply_note_sealed */
	apply_store_topic_t *topics; /* sorted by id */
	size_t topic_count;
	rr_apply_topic_ops_t topic_ops;
	rr_apply_log_ops_t log_ops;
	uint8_t *prepare_buf; /* reused to read the PREPARE payload of a COMMIT decision */
	size_t prepare_buf_cap;
	uint64_t applied_index; /* the last entry stored */
	uint64_t visible_epoch; /* counts the publishes of a visible sequence */
	uint32_t group_id;
	uint8_t role; /* RR_EXT_ROLE_* of this node in group_id, for the after_roll hook */
	bool failed;  /* a run or a table change failed: nothing more is stored */
	apply_slot_t *slots;
	rr_message_view_t *views;
	size_t scratch_cap;             /* messages that slots and views can hold */
	uint8_t *segment_buf;           /* not owned, see rr_apply_create */
	uint64_t writeback_bytes;       /* 0 is off */
	apply_writer_t *writers;        /* NULL: runs are written inline */
	_Atomic uint64_t *backlog_used; /* NULL: a full writer is waited on */
	uint64_t backlog_limit;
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
	apply_ckpt_t ckpt;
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
