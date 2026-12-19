/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_TXN_APPLY_INTERNAL_H
#define RR_TXN_APPLY_INTERNAL_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/format/principal_hash.h"
#include "ratchet/format/txn_payload.h"
#include "ratchet/txn/apply.h"
#include "ratchet/txn/idset.h"
#include "ratchet/txn/topic_marks.h"

/* A sealed file whose index job waits for the job before it. Its ids are still in the part's set.
 */
typedef struct apply_seal_wait {
	struct apply_seal_wait *next;
	uint64_t base;  /* the base offset of the file */
	uint64_t below; /* the first sequence of the file after it */
} apply_seal_wait_t;

typedef struct apply_part {
	rr_segment_t *seg;
	uint64_t next_offset;
	rr_idset_t *ids;           /* the ids of the messages of the open file, NULL until the first */
	const rr_idset_t *pending; /* the ids of the sealed file that a start_seal job holds */
	apply_seal_wait_t *wait_head; /* oldest first; the job of the head starts when pending ends */
	apply_seal_wait_t *wait_tail;
	uint64_t file_bytes; /* the open file once every run made is written. Topics with a def only */
	uint64_t file_next;  /* the offset after its last message, the same */
} apply_part_t;

/* An entry whose messages of one topic become visible once its runs are written. */
typedef struct apply_visible {
	uint64_t end_seq;
	uint32_t runs; /* runs not yet written */
} apply_visible_t;

typedef struct apply_topic {
	uint32_t id;
	uint32_t part_count;
	uint64_t next_seq;
	rr_topic_marks_t *marks; /* visible is next_seq as of the last finished entry */
	apply_part_t *parts;
	rr_idset_t *reserved;  /* the ids that prepared transactions hold, NULL until the first */
	rr_idindex_t **sealed; /* the index of each sealed file in the window, oldest first */
	size_t sealed_count;
	size_t sealed_cap;
	bool has_def;
	rr_topic_def_t def;         /* valid when has_def */
	_Atomic uint8_t ext_failed; /* bit i: the extension at def.exts[i] failed its last call */
	apply_visible_t *vis;       /* entries not yet visible, in commit order, a ring of vis_cap */
	uint64_t vis_ticket;        /* the ticket of the oldest entry */
	uint32_t vis_head;
	uint32_t vis_count;
	uint32_t vis_cap;
} apply_topic_t;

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

typedef struct apply_prepared {
	uint64_t index;
	uint64_t producer_id;
	uint64_t txn_seq;
	uint64_t prepare_ts_us;
	uint32_t payload_len;
	uint32_t msg_count;
	uint8_t owner[RR_PRINCIPAL_HASH_BYTES];
} apply_prepared_t;

/* The outcome of one entry that the client must hear about. */
typedef struct apply_result {
	uint64_t index;
	uint32_t dropped;
	bool rejected;
	uint64_t repeat_of; /* the prepared transaction that a rejected PREPARE repeats, or 0 */
} apply_result_t;

#define APPLY_RESULTS_MAX 4096u

typedef struct apply_decided {
	uint64_t index; /* the PREPARE index */
	uint64_t decided_ts_us;
	uint8_t outcome;
	uint8_t owner[RR_PRINCIPAL_HASH_BYTES]; /* all zero when unknown */
} apply_decided_t;

struct rr_apply {
	uint64_t visible_epoch; /* counts the publishes of a visible sequence. Apply thread only */
	uint64_t applied_index;
	uint64_t last_commit_ts_us;
	bool broken;
	uint8_t ext_role;      /* RR_EXT_ROLE_* of this node in ext_group_id, for the hooks */
	uint32_t ext_group_id; /* the group whose log this apply applies */
	rr_apply_topic_ops_t topic_ops;
	_Atomic int ext_state; /* rr_apply_ext_state_t. The apply thread writes it */
	apply_topic_t *topics; /* sorted by id */
	size_t topic_count;
	uint32_t topic_id_hwm;   /* the highest topic id ever added, never lowered */
	uint64_t topics_epoch;   /* counts the changes of the topic definitions */
	rr_meta_group_t *groups; /* sorted by id */
	size_t group_count;
	uint32_t group_id_hwm;          /* the highest group id ever used */
	rr_group_members_t members;     /* as of applied_index, from FOUNDING_LIST and CONFIG entries */
	uint64_t founded_index;         /* the FOUNDING_LIST entry applied, 0 before it */
	uint64_t members_changed_index; /* the last CONFIG entry applied, 0 for none */
	apply_slot_t *slots;
	rr_message_view_t *views;
	size_t scratch_cap; /* messages that slots and views can hold */
	rr_acl_table_t *acl;
	uint64_t watch_index;      /* rr_apply_watch: the entry whose outcome is kept, 0 for none */
	rr_status_t watch_result;  /* its outcome once applied */
	rr_status_t entry_refused; /* why the entry being applied was ignored, RR_OK when it was not */
	bool watch_done;           /* the watched entry was applied one by one */
	rr_cursor_table_t *cursors;
	uint64_t cursor_result_index; /* log index of the last CURSOR SET applied, 0 for none */
	rr_status_t cursor_result;
	rr_lease_table_t *leases;
	uint64_t lease_epoch; /* counts the LEASE entries applied. The apply thread writes it */
	rr_apply_log_ops_t log_ops;
	apply_prepared_t *prepared; /* sorted by index */
	size_t prepared_count;
	size_t prepared_cap;
	uint64_t prepared_bytes;
	apply_decided_t *decided; /* sorted by index */
	size_t decided_count;
	size_t decided_cap;
	uint64_t decided_retention_us;
	uint32_t decided_since_prune;
	uint64_t decision_result_index;
	rr_status_t decision_result;
	apply_result_t *results; /* by log index */
	size_t result_count;
	size_t result_cap;
	uint8_t *segment_buf;     /* not owned, see rr_apply_create */
	uint64_t writeback_bytes; /* 0 is off */
	uint8_t *prepare_buf;     /* reused to read a PREPARE payload */
	size_t prepare_buf_cap;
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
};

/* RR_ERR_NOMEM when the memory limit is hit. */
rr_status_t rr_apply_scratch_reserve(rr_apply_t *a, size_t count);

/* Apply a TOPIC_CREATE entry. See rr_apply_entry. */
rr_status_t rr_apply_topic_create(rr_apply_t *a, const rr_txlog_entry_t *e);

/* False when a topic cannot be created in this group: an unknown id, or a new one that is taken. */
bool rr_apply_group_fits(const rr_apply_t *a, uint32_t id, const char *new_name);

/* Add a group that fits. The row is copied. */
rr_status_t rr_apply_group_add(rr_apply_t *a, const rr_meta_group_t *row);

/* Apply a CONFIG entry to the member list. RR_ERR_CORRUPT for a payload that is not valid. */
rr_status_t rr_apply_members_config_entry(rr_apply_t *a, const rr_txlog_entry_t *e);

/* Apply a FOUNDING_LIST entry. A refused list logs a WARN: not an error. */
rr_status_t rr_apply_members_founding_entry(rr_apply_t *a, const rr_txlog_entry_t *e);

/* Apply a GROUP_SET entry. A row that breaks a rule is refused with a WARN: not an error. */
rr_status_t rr_apply_group_set_entry(rr_apply_t *a, const rr_txlog_entry_t *e);

/* An id that is not in the table is a no-op. */
void rr_apply_group_remove(rr_apply_t *a, uint32_t id);

/* Apply a DETACH entry. See rr_apply_entry. */
rr_status_t rr_apply_detach_entry(rr_apply_t *a, const rr_txlog_entry_t *e);

/* Apply a TOPIC_DROP entry. See rr_apply_entry. */
rr_status_t rr_apply_drop_entry(rr_apply_t *a, const rr_txlog_entry_t *e);

/* Apply a TOPIC_ALTER entry. See rr_apply_entry. */
rr_status_t rr_apply_alter_entry(rr_apply_t *a, const rr_txlog_entry_t *e);

/*
 * Give a topic other settings, with the next settings version or a later one. def is the one in the
 * table. RR_ERR_CORRUPT for a bad definition.
 */
rr_status_t rr_apply_settings(rr_apply_t *a, rr_topic_def_t *def, const rr_topic_def_t *next,
                              uint64_t index);

/* Apply a TOPIC_ATTACH entry: a new topic, or newer settings of one that exists. */
rr_status_t rr_apply_attach_entry(rr_apply_t *a, const rr_txlog_entry_t *e);

/* Apply a TOPIC_EXT entry. See rr_apply_entry. */
rr_status_t rr_apply_ext_entry(rr_apply_t *a, const rr_txlog_entry_t *e);
rr_status_t rr_apply_extfile_entry(rr_apply_t *a, const rr_txlog_entry_t *e);

/* Tell the extension ext of a topic that its state changed. def is the topic after the change. */
int rr_apply_ext_notify(const rr_apply_t *a, const rr_topic_def_t *def, uint32_t old_version,
                        const char *ext, bool was, bool now, bool blob_changed, const uint8_t *blob,
                        size_t blob_len);

/* Store the failure mask of a topic (apply_ext.c). A drop to 0 logs that publishes are open. */
void rr_apply_ext_failed_store(rr_apply_t *a, uint32_t topic_id, uint8_t mask);

/*
 * Abort every prepared transaction that has a message for the topic, with the decision time ts_us.
 * *aborted gets the count. RR_ERR_UNIMPL when a row exists and there are no log ops.
 */
rr_status_t rr_apply_prepared_abort_topic(rr_apply_t *a, uint32_t topic_id, uint64_t ts_us,
                                          size_t *aborted);

/* Apply an ACL entry. See rr_apply_entry. */
rr_status_t rr_apply_acl_entry(rr_apply_t *a, const rr_txlog_entry_t *e);

/* Apply a CURSOR entry. See rr_apply_entry. */
rr_status_t rr_apply_cursor_entry(rr_apply_t *a, const rr_txlog_entry_t *e);

/* Apply a LEASE entry. See rr_apply_entry. */
rr_status_t rr_apply_lease_entry(rr_apply_t *a, const rr_txlog_entry_t *e);

/*
 * Write the messages of a payload that the reader r has just opened. The commit time of every
 * message is commit_ts_us. payload is the buffer r reads. copy: the payload does not outlive the
 * call, so a queued run takes a copy of its messages.
 */
rr_status_t rr_apply_messages(rr_apply_t *a, const uint8_t *payload, size_t len, rr_txn_reader_t *r,
                              uint64_t commit_ts_us, uint64_t owner, bool copy, uint32_t *dropped);

/*
 * Make the run of the slots first to end of a->slots, which share a topic and a partition. Decides
 * the roll from the projected file size. Apply thread only.
 */
void rr_apply_run_make(rr_apply_t *a, const uint8_t *payload, size_t len, uint64_t commit_ts_us,
                       size_t first, size_t end, uint64_t ticket, apply_run_t *run);

/*
 * Append a run to the partition file *seg, skipping the messages the file already holds. A roll
 * puts the new file in *seg and in *fresh and the old one in *sealed (NULL for none, also on an
 * error): the caller hands it to rr_apply_seal_ids. views holds run->count messages. RR_ERR_CORRUPT
 * when the file does not have the projected size.
 */
rr_status_t rr_apply_run_exec(const apply_run_t *run, const apply_slot_t *slots, rr_segment_t **seg,
                              const rr_topic_def_t *def, rr_message_view_t *views,
                              uint8_t *segment_buf, const apply_wenv_t *env, rr_segment_t **sealed,
                              rr_segment_t **fresh);

/* Add an entry of the topic that becomes visible at end_seq after runs reports. */
rr_status_t rr_apply_visible_open(apply_topic_t *t, uint64_t end_seq, uint32_t runs,
                                  uint64_t *ticket);

/* One run of the entry ticket is written: publish every entry at the front whose runs are. */
void rr_apply_visible_done(rr_apply_t *a, apply_topic_t *t, uint64_t ticket);

/*
 * Reserve the id of every message of a PREPARE payload for owner (the PREPARE log index), all or
 * none. *conflict is set when an id is already in a window: nothing stays reserved then.
 */
rr_status_t rr_apply_ids_reserve(rr_apply_t *a, const uint8_t *payload, size_t len, uint64_t owner,
                                 bool *conflict);

/*
 * Is the id taken in this topic: reserved, in a memory set of its partition part, or in the index
 * of a sealed file of part with a message in the window that is not newer than the apply. *owner is
 * the reserving PREPARE, 0 for a message. An index that cannot be read is an error: the answer is
 * unknown and the apply must stop.
 */
rr_status_t rr_apply_id_probe(const apply_topic_t *t, uint32_t part, const uint8_t *id, bool *taken,
                              uint64_t *owner);

/* Add the id of a message with this sequence to the memory set of its partition part. */
rr_status_t rr_apply_id_add(apply_topic_t *t, uint32_t part, const uint8_t *id, uint64_t seq);

/* The id that owner reserved becomes a message of partition part with this sequence. */
rr_status_t rr_apply_id_settle(apply_topic_t *t, uint32_t part, const uint8_t *id, uint64_t owner,
                               uint64_t seq);

/* Raise the floor of every memory set of the topic and give back what falls below it. */
void rr_apply_topic_floor_ids(apply_topic_t *t, uint64_t first_seq);

/* Free the memory sets of the topic and the sealed files that wait for their index job. */
void rr_apply_topic_free_ids(apply_topic_t *t);

/* Take over an opened index of a sealed file. It is closed with the topic. */
rr_status_t rr_apply_topic_add_sealed(apply_topic_t *t, rr_idindex_t *index);

/* Close the indexes of the sealed files that hold nothing at or above the first sequence. */
void rr_apply_topic_trim_sealed(apply_topic_t *t, uint64_t first_seq);

void rr_apply_topic_free_sealed(apply_topic_t *t);

/*
 * The partition file old of the topic has just been sealed and the next batch starts at next_seq:
 * give old and the ids of the partition to a start_seal job, or queue the file behind the job that
 * runs (closing old). Takes over old.
 */
void rr_apply_seal_ids(rr_apply_t *a, apply_topic_t *t, uint32_t part, rr_segment_t *old,
                       uint64_t next_seq);

/* Give back the ids that owner reserved with this payload. */
rr_status_t rr_apply_ids_release(rr_apply_t *a, const uint8_t *payload, size_t len, uint64_t owner);

/* Note an outcome for the client. Nothing is kept for a clean entry. */
rr_status_t rr_apply_result_add(rr_apply_t *a, uint64_t index, uint32_t dropped, bool rejected,
                                uint64_t repeat_of);

/* Read the PREPARE payload of a row into a->prepare_buf. */
rr_status_t rr_apply_read_prepare(rr_apply_t *a, const apply_prepared_t *p);

/* Apply a PREPARE, a COMMIT with the DECISION flag, or an ABORT entry. See rr_apply_entry. */
rr_status_t rr_apply_prepare_entry(rr_apply_t *a, const rr_txlog_entry_t *e);
rr_status_t rr_apply_decision_entry(rr_apply_t *a, const rr_txlog_entry_t *e);

/* Insert a prepared row, keeping the table sorted. */
rr_status_t rr_apply_prepared_add(rr_apply_t *a, const rr_prepared_row_t *row);

/* Free the rows and the buffer. */
void rr_apply_prepared_free(rr_apply_t *a);

/* Index of the topic in a->topics, or SIZE_MAX. */
size_t rr_apply_find_topic(const rr_apply_t *a, uint32_t topic_id);

#endif
