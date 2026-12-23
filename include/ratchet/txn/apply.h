/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_APPLY_H
#define RR_APPLY_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/format/acl.h"
#include "ratchet/format/principal_hash.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/storage/idindex.h"
#include "ratchet/storage/metafile.h"
#include "ratchet/storage/segment.h"
#include "ratchet/txn/acl.h"
#include "ratchet/txn/cursor.h"
#include "ratchet/txn/idset.h"
#include "ratchet/txn/lease.h"
#include "ratchet/txn/topic_marks.h"

/*
 * The apply step copies the messages of committed log entries into topic segments. It runs in log
 * order and is deterministic: topic sequence, partition and offset depend only on the log, so every
 * node writes the same messages at the same offsets. One thread owns an apply.
 *
 * Per entry, each message gets the next topic sequence of its topic, and a partition from
 * rr_partition_for over its message id. The messages of one partition go to its segment as one
 * batch. The commit time of the entry is the time of every message in it.
 *
 * Replay: a segment can hold more than the checkpoint says. Messages whose offset is below the
 * segment's next offset are skipped, so applying an entry twice writes it once. Sequences and
 * offsets still advance for skipped messages.
 *
 * Roll: before it writes to a partition, the apply asks the roll op for a new segment when the
 * current one is at least the topic's segment_bytes. It never rolls an empty segment, so a segment
 * can pass segment_bytes by one batch. Roll points depend on file size, so nodes may differ in
 * where a partition's files end. Offsets, sequences and partitions do not differ.
 *
 * The apply does not sync or close segments. The caller owns the writers. It opens the segments of
 * a new topic only through the topic ops (see rr_apply_set_topic_ops).
 * Duplicate message ids: a topic keeps the ids of its messages from its first sequence on (the
 * window is the retention). A message whose id is in the window is dropped: it gets no sequence
 * and no offset, and the first message stays. A PREPARE reserves the ids of its messages, so the
 * transaction promises that its COMMIT cannot conflict. A PREPARE with an id in the window is
 * rejected as a whole and leaves no row. See rr_apply_take_prepare.
 */
typedef struct rr_apply rr_apply_t;

typedef struct rr_apply_topic {
	uint32_t topic_id;
	uint32_t partition_count; /* above zero */
	/* One writer per partition. The apply copies the pointers, the caller keeps the writers. */
	rr_segment_t *const *segments;
	uint64_t next_seq; /* the sequence of the next message of the topic. At least 1 */
	/* The offset the apply expects to assign next in each partition, or NULL for all zero. */
	const uint64_t *next_offsets;
	/* The topic's config, copied, or NULL for a topic made by the caller. */
	const rr_topic_def_t *def;
	uint64_t first_seq; /* messages below it are gone. 0 means 1 */
} rr_apply_topic_t;

/*
 * How the apply gets the segments of a topic that an entry adds. open_topic fills
 * segments[0 .. partition_count) with one writer per partition. It must open a segment that already
 * exists (replay applies an entry again after a crash) and create it otherwise. synced_next is the
 * checkpoint's next offset of each partition, or NULL when the checkpoint does not hold the topic:
 * every message below it was synced. The caller keeps the writers and closes them.
 */
/* Where scan_ids puts what it finds. */
typedef struct rr_apply_id_sink {
	rr_status_t (*message)(void *ctx, uint64_t seq, const uint8_t *id);
	rr_status_t (*sealed)(void *ctx, rr_idindex_t *index);
	void *ctx;
} rr_apply_id_sink_t;

/* What this node can do with the extensions that its topics enable. See rr_apply_ext_check. */
typedef enum {
	RR_APPLY_EXT_OK = 0,            /* every enabled extension is loaded */
	RR_APPLY_EXT_NOT_ELECTABLE = 1, /* one is missing and has no apply-path hooks */
	RR_APPLY_EXT_STOPPED = 2        /* one is missing and has apply-path hooks */
} rr_apply_ext_state_t;

typedef struct rr_apply_topic_ops {
	rr_status_t (*open_topic)(void *ctx, const rr_topic_def_t *def, const uint64_t *synced_next,
	                          rr_segment_t **segments);
	/*
	 * Start the next segment of a partition. The old writer is full and holds every message below
	 * rr_segment_next_offset. roll makes the data of the old one durable, makes a writer whose base
	 * offset is that next offset, and returns it in *fresh. The old writer stays open: the apply
	 * gives it to start_seal, or closes it. NULL means the topic never rolls. With writers it runs
	 * on the writer thread of the partition: it may read only what does not change while the apply
	 * runs.
	 */
	rr_status_t (*roll)(void *ctx, const rr_topic_def_t *def, uint32_t part, rr_segment_t *old,
	                    rr_segment_t **fresh);
	/*
	 * Delete the files of a partition that end at or below floor_offset, never the newest. A file
	 * that is already gone is not an error. A failure is logged and the apply goes on: the files
	 * stay until a later DETACH. index is the DETACH entry. With writers it runs on the apply
	 * thread once the writers of the topic's partitions wrote past that entry, so later entries
	 * may be applied before it. NULL means the topic never deletes.
	 */
	rr_status_t (*detach)(void *ctx, const rr_topic_def_t *def, uint32_t part,
	                      uint64_t floor_offset, uint64_t index);
	/*
	 * Forget a topic that the entry at index drops: it is no longer in the apply. The writers may
	 * still hold its segments, so the files stay. A failure is logged and the apply goes on. NULL
	 * means nothing is done.
	 */
	rr_status_t (*drop)(void *ctx, const rr_topic_def_t *def, uint64_t index);
	/*
	 * Close the segments of a topic dropped at index and take its files away. It runs once every
	 * writer of the topic passed that entry, later entries may be applied before it; with no
	 * writers, right after drop. A failure is logged and the apply goes on. NULL means nothing.
	 */
	rr_status_t (*drop_files)(void *ctx, const rr_topic_def_t *def, uint64_t index);
	/*
	 * Fill the duplicate window of a topic that is restored from a checkpoint. The op goes through
	 * the files of every partition and, for the messages with a sequence in [first_seq, end_seq):
	 * gives the id of each message of the open file to sink->message, and hands each sealed file
	 * to sink->sealed as an opened id index (the op rebuilds a missing or damaged index first).
	 * sink->sealed takes ownership of the handle. A failure stops the start. NULL means the window
	 * starts empty.
	 */
	rr_status_t (*scan_ids)(void *ctx, const rr_topic_def_t *def, uint64_t first_seq,
	                        uint64_t end_seq, const rr_apply_id_sink_t *sink);
	/*
	 * Start the background job that writes the indexes of the sealed file of partition part at
	 * base_offset. old is its handle, which the job takes over on every outcome, or NULL when the
	 * file waited behind the job before it and the job opens it by path. ids is the id set of the
	 * file, which nobody writes from now on: its entries below `below` go to the id index, the
	 * others are messages of later files. The job hands the result back through
	 * rr_apply_seal_done and destroys ids when it ends. An error means no job: ids stay with the
	 * apply. The apply starts one job per partition at a time, in roll order. NULL means no index
	 * is made.
	 */
	rr_status_t (*start_seal)(void *ctx, const rr_topic_def_t *def, uint32_t part,
	                          rr_segment_t *old, uint64_t base_offset, uint64_t below,
	                          rr_idset_t *ids);
	/*
	 * Store the blob of an extension on a topic, durable before the call returns, and replace the
	 * one that is there. A blob of length 0 is stored as an empty blob. encrypted is the flag of
	 * the topic: the blob is sealed on disk when it is set. A failure stops the apply. NULL means
	 * no blob is stored.
	 */
	rr_status_t (*ext_blob_write)(void *ctx, uint32_t topic_id, bool encrypted,
	                              const char *ext_name, const uint8_t *blob, size_t len);
	/* Delete the blob of an extension on a topic. A blob that is not there is not an error. */
	rr_status_t (*ext_blob_remove)(void *ctx, uint32_t topic_id, const char *ext_name);
	/*
	 * Read the blob of an extension on a topic, as ext_blob_write stored it. *blob is a new buffer
	 * that the caller frees with rr_free, NULL when *len is 0. RR_ERR_NOT_FOUND when there is no
	 * file: a topic created with the extension has none, and the restore gives an empty blob.
	 * NULL means rr_apply_ext_restore does nothing.
	 */
	rr_status_t (*ext_blob_read)(void *ctx, uint32_t topic_id, bool encrypted, const char *ext_name,
	                             uint8_t **blob, size_t *len);
	/*
	 * Called when the extension state of this node changes (see rr_apply_ext_check). ext and
	 * topic_id name the first extension that is missing, or "" and 0 for RR_APPLY_EXT_OK. NULL
	 * means nobody is told.
	 */
	void (*ext_state)(void *ctx, rr_apply_ext_state_t state, const char *ext, uint32_t topic_id);
	/*
	 * The replicated files of an extension (EXT_FILE entries). file_version stores 0 in *version
	 * for a file that is not there. file_write replaces the file with this version, durable before
	 * the call returns. file_remove deletes the file, and a file that is not there is not an error.
	 * A failure of the three stops the apply. NULL file_version, file_write or file_remove means
	 * the entry is ignored.
	 */
	rr_status_t (*file_version)(void *ctx, const char *ext, const char *name, uint32_t *version);
	rr_status_t (*file_write)(void *ctx, const char *ext, const char *name, uint32_t version,
	                          const uint8_t *data, size_t len);
	rr_status_t (*file_remove)(void *ctx, const char *ext, const char *name);
	/*
	 * The topics are definitions only: no segments, no duplicate window and no extension hooks.
	 * Such an apply takes no messages. Of the other ops it calls drop, and the blob and file ops.
	 */
	bool definitions_only;
	void *ctx;
	/*
	 * Called on the apply thread once a roll of a partition is reported: old was sealed, fresh is
	 * the writer that roll made. NULL means nothing is done. A failure stops the apply.
	 */
	rr_status_t (*rolled)(void *ctx, rr_segment_t *old, rr_segment_t *fresh);
	/*
	 * Called on the apply thread at a checkpoint begin when a store saves it (see
	 * rr_apply_store_config_t.save): add to image what the apply does not hold. A failure fails the
	 * begin. NULL means nothing is added.
	 */
	rr_status_t (*checkpoint_fill)(void *ctx, rr_meta_t *image);
} rr_apply_topic_ops_t;

/* Without ops, a TOPIC_CREATE entry returns RR_ERR_UNIMPL. The apply copies the table. */
void rr_apply_set_topic_ops(rr_apply_t *a, const rr_apply_topic_ops_t *ops);

/*
 * The end of a start_seal job of partition part of the topic: ix is the opened id index of the
 * sealed file (NULL when it had no id) and rest the ids of the messages of later files. On RR_OK
 * the apply takes over ix and stops reading ids. RR_ERR_NOT_FOUND when ids is not the set that the
 * partition hands to a job: the topic was dropped, or the apply is not the one that started it.
 * RR_ERR_NOMEM changes nothing that the answers depend on: call again later. Apply thread only.
 */
rr_status_t rr_apply_seal_done(rr_apply_t *a, uint32_t topic_id, uint32_t part,
                               const rr_idset_t *ids, rr_idindex_t *ix,
                               const rr_idindex_entry_t *rest, size_t n_rest);

/*
 * True when the sealed file of the partition at base_offset waits for its index job to start: it
 * must stay on disk. Apply thread only.
 */
bool rr_apply_seal_waits(const rr_apply_t *a, uint32_t topic_id, uint32_t part,
                         uint64_t base_offset);

/* The group and the RR_EXT_ROLE_* that the extension events of later entries carry. */
void rr_apply_set_ext_role(rr_apply_t *a, uint32_t group_id, uint32_t role);

/*
 * Look at every extension that a topic has enabled and ask whether this node has loaded it. The
 * apply calls it after an entry adds, drops or changes a topic. The server also calls it after a
 * checkpoint restore and after a reload that loaded an extension. Apply thread only. Returns the
 * state and tells ext_state of the topic ops when it changed.
 */
rr_apply_ext_state_t rr_apply_ext_check(rr_apply_t *a);

/*
 * Tell every loaded extension that a topic has enabled its blob, with on_topic_ext_changed (old
 * version 0, blob_changed 1), as if the topic were just created with it. The checkpoint restore
 * calls no hook, so the server calls this after the restore and the replay, and after a reload
 * that loaded an extension. A blob that cannot be read, or a call that fails, closes the topic on
 * this node, as in the apply. Apply thread only.
 */
void rr_apply_ext_restore(rr_apply_t *a);
/* The same for the topics that are closed: a file that an extension needs may have arrived. */
void rr_apply_ext_retry(rr_apply_t *a);

/*
 * True when an extension that the topic has enabled failed to build its state (its hook
 * on_topic_ext_changed returned a non-zero code) on this node. The server must refuse publishes to
 * the topic. Consume stays open. It is local to this node, it is not replicated and not saved in
 * the checkpoint. It clears when the next call of each failed extension succeeds or the extension
 * is disabled on the topic. The apply itself never fails because of the extension.
 */
bool rr_apply_topic_closed(const rr_apply_t *a, uint32_t topic_id);

/*
 * The data groups: the default one once it is seeded, and those from the TOPIC_CREATE entries. at
 * gives row i in id order, or NULL. find gives the id of a name, or RR_ERR_NOT_FOUND. next_id is
 * the id for a new group, 0 when there is none left or the table is full. Apply thread only.
 */
size_t rr_apply_group_count(const rr_apply_t *a);
const rr_meta_group_t *rr_apply_group_at(const rr_apply_t *a, size_t i);
rr_status_t rr_apply_group_find(const rr_apply_t *a, const char *name, uint32_t *id);
uint32_t rr_apply_group_next_id(const rr_apply_t *a);

/*
 * The group that a drop of this topic deletes, because it has no other topic. NULL when the group
 * stays: the default group always does. Valid until the table changes. Apply thread only.
 */
const rr_meta_group_t *rr_apply_group_emptied(const rr_apply_t *a, uint32_t topic_id);

/*
 * True for a group that was deleted: its id was handed out and it is not in the table. A table that
 * is behind does not know an id above its mark, so that group is not deleted. Apply thread only.
 */
bool rr_apply_group_deleted(const rr_apply_t *a, uint32_t id);

/* The row of a group, or NULL. Valid until the table changes. */
const rr_meta_group_t *rr_apply_group_row(const rr_apply_t *a, uint32_t id);

/*
 * Add the row of the default group when the table has none: its name, every node, no voters of its
 * own, changed index 0. Every node adds the same row, so it is not a log entry. Apply thread only.
 */
rr_status_t rr_apply_group_seed_default(rr_apply_t *a);

/* Take the group table and the member list of a checkpoint (rr_apply_members_load). */
rr_status_t rr_apply_group_load(rr_apply_t *a, const rr_meta_t *m);

/*
 * The members of this group as of the applied index, changed only by FOUNDING_LIST and CONFIG
 * entries in log order, so every node has the same list at the same index. A new log (applied
 * index 0) starts from the members of the checkpoint, a later one from its applied members.
 * RR_ERR_CORRUPT for a list that does not fit. Apply thread only.
 */
const rr_group_members_t *rr_apply_members(const rr_apply_t *a);
rr_status_t rr_apply_members_load(rr_apply_t *a, const rr_meta_t *m);

/* The log index of the applied FOUNDING_LIST entry, 0 before it. Apply thread only. */
uint64_t rr_apply_founded_index(const rr_apply_t *a);

/* The log index of the last CONFIG entry applied, 0 for none: a FOUNDING_LIST base index. */
uint64_t rr_apply_members_changed_index(const rr_apply_t *a);

/* Counts the changes of the topic definitions. Starts at 0 in a new apply. Apply thread only. */
uint64_t rr_apply_topics_epoch(const rr_apply_t *a);

/* The state of the last check. Safe from any thread. */
rr_apply_ext_state_t rr_apply_ext_state(const rr_apply_t *a);

/*
 * The outcome of the entry at index, when it needs a reply to the client: a COMMIT that dropped
 * messages (*dropped is their count) or a PREPARE that was rejected (*rejected). Returns false
 * when the entry has no such outcome. The outcome is removed. The apply keeps the latest 4,096.
 */
bool rr_apply_take_result(rr_apply_t *a, uint64_t index, uint32_t *dropped, bool *rejected);

/*
 * The outcome of the PREPARE entry at index, removed as in rr_apply_take_result. RR_OK sets *txn to
 * the transaction id: index, or the id of the open prepared transaction that the entry repeats (see
 * rr_apply_prepared_match). RR_ERR_CONFLICT when a message id was taken.
 */
rr_status_t rr_apply_take_prepare(rr_apply_t *a, uint64_t index, uint64_t *txn);

/*
 * True when an open prepared transaction of the owner has exactly these messages, by topic and
 * message id. *txn is its id. msgs holds count messages as in a PREPARE payload, with no message id
 * twice. The values are not compared.
 */
bool rr_apply_prepared_match(const rr_apply_t *a, const uint8_t owner[RR_PRINCIPAL_HASH_BYTES],
                             const uint8_t *msgs, size_t len, uint32_t count, uint64_t *txn);

/*
 * Reserve the ids of every prepared transaction in the table. Call once at start, after the
 * topics and the prepared table are loaded and the log ops are set, before the first entry.
 * RR_ERR_CORRUPT when two prepared transactions hold the same id.
 */
rr_status_t rr_apply_ids_restore(rr_apply_t *a);

/*
 * applied_index is the last log index already applied, 0 for a new log. segment_buf is the buffer
 * of rr_segment_append_batch. It outlives the apply step and no other thread uses it. NULL when the
 * log holds no messages.
 */
rr_status_t rr_apply_create(uint64_t applied_index, uint8_t *segment_buf, rr_apply_t **out);

/* Stops the writers first. */
void rr_apply_destroy(rr_apply_t *a);

/*
 * Writers: each partition's runs go to one writer thread, (topic_id * 31 + partition) % count,
 * fixed for the topic's life. The writer owns the segment handles of its partitions: it appends,
 * rolls and writes back. The apply thread owns everything else and publishes visible in commit
 * order once the writers report. A COMMIT run reads its payload in the entry that the caller
 * keeps until rr_apply_written_index passes it; a decision run gets a copy. A topic add, an
 * extension change, a topic removal and a DETACH go to the writers in order with the runs, without
 * a wait: a DETACH deletes its files and a drop calls drop_files once the writers passed it. The
 * sync and the synchronous checkpoint drain the writers first.
 *
 * A run that finds the disk full or no memory (RR_ERR_NOSPACE, RR_ERR_NOMEM) is not reported: it
 * stays at the head of its writer, which is stalled (rr_apply_writers_stalled) and tries it again
 * every RR_APPLY_WRITER_RETRY_MS; a roll it made is not made again. A run that does not fit a full
 * writer, busy or stalled, waits for room on the thread that stores. Manual mode writes the queued
 * runs there instead: a stalled writer under a clock that never passes the retry never returns.
 * Any other failure is reported. Inline runs never stall: a failure is reported at once.
 */
typedef struct rr_apply_writers_config {
	uint32_t count; /* 0: runs are written inline on the apply thread */
	bool manual;    /* no thread: rr_apply_writers_drain writes the queued runs on the caller */
	void (*wake)(void *ctx); /* a writer has reported, from the writer thread. NULL for none */
	void *ctx;
	rr_status_t (*now)(uint64_t *us); /* the clock of the retry, any thread. NULL: monotonic */
#ifdef RR_TEST_HOOKS
	/* The status that the next run fails with before it writes, RR_OK for none. Any thread. */
	rr_status_t (*test_fail)(void *ctx);
	/*
	 * The status that the next table addition of a writer fails with, RR_OK for none. Any thread.
	 */
	rr_status_t (*test_table_fail)(void *ctx);
#endif
} rr_apply_writers_config_t;

#define RR_APPLY_WRITER_RETRY_MS 1000u

/* Start after the replay, before the next entry. Count 0 starts nothing. Apply thread only. */
rr_status_t rr_apply_writers_start(rr_apply_t *a, const rr_apply_writers_config_t *cfg);

/*
 * Wait until every queued run is written and reported, and take the reports (manual mode writes
 * them here). The first failed report is returned: the apply is broken then. A stalled writer is
 * not waited on: its status is returned and the apply is not broken. Apply thread only.
 * RR_ERR_INVALID while a store runs: see rr_apply_store_drain.
 */
rr_status_t rr_apply_writers_drain(rr_apply_t *a);

/*
 * Take the reports that are in, without waiting. A failed report is returned as drain does.
 * RR_ERR_INVALID while a store runs: see rr_apply_store_poll.
 */
rr_status_t rr_apply_writers_poll(rr_apply_t *a);

/*
 * Drain, stop and join the writers and free them. The runs of a stalled writer are dropped: the log
 * still holds them, and the apply saves no checkpoint after that. NULL or no writers is a no-op.
 */
void rr_apply_writers_stop(rr_apply_t *a);

/*
 * Whether a writer is stalled: *st is its status (RR_ERR_NOSPACE or RR_ERR_NOMEM) and *since_us
 * the time on the writers' clock when the first stalled writer stalled. Apply thread only.
 */
bool rr_apply_writers_stalled(const rr_apply_t *a, rr_status_t *st, uint64_t *since_us);

/* Whether a DETACH waits for its writers before its files are deleted. Apply thread only. */
bool rr_apply_detach_pending(const rr_apply_t *a);

/*
 * The last log index whose payload no queued run reads: the applied index when nothing is queued.
 * With a store thread, the value it published. Apply thread only.
 */
uint64_t rr_apply_written_index(const rr_apply_t *a);

/*
 * Save the image of a checkpoint whose sizes are all in, durable before it returns. It runs on
 * the store thread, or on the apply thread when no store runs. A failure fails the checkpoint.
 */
typedef rr_status_t (*rr_apply_checkpoint_save_fn)(void *ctx, const rr_meta_t *image);

/*
 * The store thread of a data group: the apply thread decides each entry (sequences, tables, the
 * outcome for the client) and hands it over in a ring; the store thread stores it (runs to the
 * writers, or written inline with no writers) and publishes visible and the written index. What
 * the store finds for the apply thread (a rolled file, a DETACH or a drop the writers passed, the
 * store half of a checkpoint) comes back as a note that rr_apply_store_poll or _drain runs on the
 * apply thread, with the topic ops. The payload of an entry in the ring stays in the consensus
 * window until the written index passes it (rr_apply_entry_keep says which entries). A store
 * failure holds every later entry: poll returns it and rr_apply_entry refuses.
 *
 * With a cold read the apply thread never waits for the ring: an entry that finds it full, or that
 * may not be kept, skips it, and so does every entry after it until the store has stored all that
 * was decided. The store reads the skipped entries with cold_read, in index order, into buffers of
 * its own. Without a cold read a full ring makes the apply thread wait.
 */

/*
 * Read the entry at index of the group's log into buf: the contract of rr_txlog_reader_read. The
 * store thread, or the manual caller. Only an index the apply decided is asked for.
 */
typedef rr_status_t (*rr_apply_cold_read_fn)(void *ctx, uint64_t index, uint8_t *buf, size_t cap,
                                             size_t *used, rr_txlog_entry_t *out);

typedef struct rr_apply_store_config {
	bool manual;             /* no thread: poll and drain run the store on the caller */
	uint32_t ring_entries;   /* a power of two, 2 or more; 0 for the default */
	void (*wake)(void *ctx); /* the store moved something for the apply thread. Store thread */
	void *ctx;
	/* Saves each checkpoint, also after the stop. NULL: the caller saves what finish fills. */
	rr_apply_checkpoint_save_fn save;
	void *save_ctx;
	rr_apply_cold_read_fn cold_read; /* NULL: a full ring waits */
	void *cold_ctx;
	/* The clock of the behind and caught-up lines, Raft thread. NULL: monotonic. */
	rr_status_t (*now)(uint64_t *us);
#ifdef RR_TEST_HOOKS
	/*
	 * A point in the store's step, on the store thread or the manual caller. where 0: after the
	 * due directives ran, before the next entry is taken. where 1: before a drain is answered.
	 */
	void (*test_step)(void *ctx, int where);
#endif
} rr_apply_store_config_t;

/*
 * Start after the replay and after rr_apply_writers_start. An apply with definitions only starts
 * nothing. RR_ERR_INVALID for a bad ring size or a store that runs. Apply thread only.
 */
rr_status_t rr_apply_store_start(rr_apply_t *a, const rr_apply_store_config_t *cfg);

/*
 * Settle, stop and join the store. Before rr_apply_writers_stop. No store is a no-op. An apply
 * whose store left decided entries (rr_apply_store_behind) takes no further entry. Apply thread
 * only.
 */
void rr_apply_store_stop(rr_apply_t *a);

/*
 * The first half of a stop: wait until every entry in the ring is stored and written, as
 * rr_apply_store_drain does, but read no entry from the log. *left is the number of decided
 * entries the store did not store: the next start stores them from the log. The caller decides no
 * entry after it. Without a running store: rr_apply_writers_drain, and *left is what a stopped
 * store left. Apply thread only.
 */
rr_status_t rr_apply_store_settle(rr_apply_t *a, uint64_t *left);

/*
 * True when the store will not store every decided entry: it settled and left some, or it stopped
 * below the applied index. A checkpoint is refused then. Apply thread only.
 */
bool rr_apply_store_behind(const rr_apply_t *a);

typedef struct rr_apply_store_stats {
	uint64_t cold_entries;  /* entries the store read from the log */
	uint64_t cold_episodes; /* runs of such entries */
} rr_apply_store_stats_t;

/* Counters of the store since its start, all 0 without one. Any thread. */
void rr_apply_store_stats(const rr_apply_t *a, rr_apply_store_stats_t *out);

/*
 * Run what the store sent back, without waiting. The first failure of the store, of a writer or of
 * a topic op is returned. Without a store: rr_apply_writers_poll. Apply thread only.
 */
rr_status_t rr_apply_store_poll(rr_apply_t *a);

/*
 * Wait until every decided entry is stored and written, then poll: the entries that skipped the
 * ring are read from the log first. A stalled writer is not waited on: its status is returned, as
 * is RR_ERR_NOMEM when the store has no memory for an entry it must read. Without a store:
 * rr_apply_writers_drain. Apply thread only.
 */
rr_status_t rr_apply_store_drain(rr_apply_t *a);

/*
 * The last entry the store stored: the applied index without a running store, also after a stop
 * that left entries (rr_apply_store_behind tells). Apply thread only.
 */
uint64_t rr_apply_store_index(const rr_apply_t *a);

/* RR_ERR_INVALID for a bad description or a topic id that is already added. */
rr_status_t rr_apply_add_topic(rr_apply_t *a, const rr_apply_topic_t *t);

/*
 * Apply one entry. An index at or below the applied index is a no-op. A gap returns
 * RR_ERR_INVALID. NOOP and CONFIG entries only advance the index. A committed entry that names an
 * unknown topic or has a bad payload returns RR_ERR_CORRUPT. After any failure inside a commit or
 * a topic create the apply is unusable and every later call returns RR_ERR_IO: the node must stop
 * and recover.
 *
 * A TOPIC_CREATE entry adds an empty topic (next sequence 1) through the topic ops. A topic id or
 * name that is already in use makes the entry a no-op with a warning, the same on every node: the
 * leader checks before it proposes, but two entries can race. A bad payload returns RR_ERR_CORRUPT.
 */
rr_status_t rr_apply_entry(rr_apply_t *a, const rr_txlog_entry_t *e);

/*
 * rr_apply_entry for a caller that holds the entry's bytes for the store. may_keep false: the
 * caller would rather not, so with a cold read the entry skips the ring. *kept: something still
 * reads e->payload after the call, until rr_apply_written_index passes e->index: the entry is in
 * the ring, or no store runs and a queued run reads it. Without a cold read may_keep changes
 * nothing. rr_apply_entry is this call with may_keep true.
 */
rr_status_t rr_apply_entry_keep(rr_apply_t *a, const rr_txlog_entry_t *e, bool may_keep,
                                bool *kept);

/*
 * Sync every segment. *synced_index is the applied index from before the sync: every entry up to
 * it is durable in the segments. This is the value for the checkpoint. RR_ERR_INVALID while a
 * store runs.
 */
rr_status_t rr_apply_sync(rr_apply_t *a, uint64_t *synced_index);

/* A segment that holds this many bytes not yet written back starts its writeback. 0 is off. */
void rr_apply_writeback_set_bytes(rr_apply_t *a, uint64_t bytes);

/* Start writing back every segment's appended bytes, without waiting; writers start it in order. */
rr_status_t rr_apply_writeback_all(rr_apply_t *a);

/*
 * The largest commit time of the COMMIT entries applied so far. After a restart, seed it with the
 * value from the checkpoint before the first rr_apply_entry.
 */
void rr_apply_set_last_commit_ts(rr_apply_t *a, uint64_t ts_us);
uint64_t rr_apply_last_commit_ts(const rr_apply_t *a);

/*
 * Sync every segment, then write the applied index, the last commit time and the next sequence and
 * offsets of every topic into m. Other fields of m (group, members) are not touched. Without a save
 * function the caller then saves m with rr_meta_save; with one the image is already saved. On an
 * error m may be partly updated: do not save it. Waits for the writers: begin, drain and finish in
 * one call. A pending checkpoint is abandoned first.
 */
rr_status_t rr_apply_checkpoint(rr_apply_t *a, rr_meta_t *m);

/*
 * A checkpoint that does not wait for the writers. Begin captures the state at the applied index
 * (*index) and queues a SYNC behind every run on each writer; without writers it syncs here. Poll
 * sets *ready once every writer synced its partitions; a failed sync is returned. Poll takes the
 * writers' reports, so a topic op may abandon the checkpoint inside it: that poll is RR_OK and not
 * ready, and the next one RR_ERR_INVALID. With a save function the image (the captured state, the
 * checkpoint_fill op's part and the synced sizes) is saved once every size is in, before poll is
 * ready; a failed save is returned. Finish writes the captured state and the synced sizes into m,
 * as rr_apply_checkpoint does; it does not poll a checkpoint that is in. Abandon forgets it: a
 * later ack is ignored, and one that the store holds may still be saved but is never handed over.
 * One at a time: begin abandons a pending one. Begin is RR_ERR_INVALID while
 * rr_apply_store_behind: the offsets would be older than the index. Apply thread only.
 */
rr_status_t rr_apply_checkpoint_begin(rr_apply_t *a, uint64_t *index);
rr_status_t rr_apply_checkpoint_poll(rr_apply_t *a, bool *ready);
rr_status_t rr_apply_checkpoint_finish(rr_apply_t *a, rr_meta_t *m);
void rr_apply_checkpoint_abandon(rr_apply_t *a);

uint64_t rr_apply_applied_index(const rr_apply_t *a);

/*
 * The topic mask for the extension hooks of one topic: the OR of rr_hooks_ext_bit for each
 * extension enabled on it. RR_EXT_MASK_ALL (no scope check) when no loaded extension is
 * topic-scoped. Call from the Raft thread.
 */
uint32_t rr_apply_ext_mask(const rr_topic_def_t *def);

/* RR_OK and *id for a topic made by TOPIC_CREATE with this name, else RR_ERR_NOT_FOUND. */
rr_status_t rr_apply_find_topic_name(const rr_apply_t *a, const char *name, uint32_t *id);

/*
 * ACL entries change the ACL table. A change that fails its checks (version, missing rule, full
 * table) is a no-op with a warning, the same on every node: rr_apply_watch_result tells which. A
 * bad payload returns RR_ERR_CORRUPT.
 */
const rr_acl_table_t *rr_apply_acl(const rr_apply_t *a);

/* Seed the table from the checkpoint, before the first rr_apply_entry. */
rr_status_t rr_apply_acl_load(rr_apply_t *a, uint64_t version, const rr_acl_rule_t *rules,
                              size_t count);

/*
 * Keep the outcome of the entry at index, replacing the last watch. The outcome is RR_OK, or why
 * the apply ignored it, the same on every node: RR_ERR_EXISTS (topic id or name in use),
 * RR_ERR_CONFLICT (a version is not the expected one, or a new group name is in use),
 * RR_ERR_NOT_FOUND (unknown topic, or the group of a create is gone), RR_ERR_LIMIT (no file version
 * left), or the status of an ACL change that failed its checks.
 */
void rr_apply_watch(rr_apply_t *a, uint64_t index);

/*
 * True with *status once the watched entry is applied. False before that, and also after when it
 * was not applied one by one (a checkpoint covered it): its outcome is then unknown here.
 */
bool rr_apply_watch_result(const rr_apply_t *a, rr_status_t *status);

/*
 * CURSOR entries change the cursor table (txn/cursor.h). An UPDATE row merges by generation: a
 * stale row is dropped without a warning, because acks race with a SEEK. A row for an unknown
 * topic, or with a value at or above the next sequence of its topic, is dropped with a warning. A
 * SET (from a SEEK) that finds another generation, an unknown topic or a value above the last
 * sequence is a no-op with a warning: rr_apply_cursor_result tells which. All of this is the same
 * on every node. A bad payload returns RR_ERR_CORRUPT.
 */
const rr_cursor_table_t *rr_apply_cursors(const rr_apply_t *a);

/* Seed the table from the checkpoint, before the first rr_apply_entry. */
rr_status_t rr_apply_cursor_load(rr_apply_t *a, const rr_cursor_t *rows, size_t count);

/* The status of the last SET entry applied, and its log index. Index 0 means none yet. */
uint64_t rr_apply_cursor_result(const rr_apply_t *a, rr_status_t *status);

/*
 * LEASE entries change the lease table (txn/lease.h). An ASSIGN replaces any owner. With the fence
 * flag it first bumps the generation of the cursor table, which must hold the expected one, so the
 * old owner's acks are dropped: any other generation, or an unknown topic, is a no-op with a
 * warning. Without the flag the generation stays. A RELEASE clears the lease only when the named
 * node and session still own it. The same on every node. A bad payload returns RR_ERR_CORRUPT.
 */
const rr_lease_table_t *rr_apply_leases(const rr_apply_t *a);

/* How many LEASE entries were applied: a change tells a reader to look at the table again. */
uint64_t rr_apply_lease_epoch(const rr_apply_t *a);

/* Seed the table from the checkpoint, before the first rr_apply_entry. */
rr_status_t rr_apply_lease_load(rr_apply_t *a, const rr_lease_t *rows, size_t count);

/*
 * Prepared transactions. A PREPARE entry adds a row to the prepared table and writes nothing to the
 * segments. The transaction id is the log index of the PREPARE entry. A COMMIT entry with the
 * DECISION flag (format/txn_payload.h) reads the PREPARE payload through the log reader, writes its
 * messages with the commit time of the decision, and moves the row to the decided table. An ABORT
 * entry moves the row with no write. A decision for an id that is not prepared (a repeat, or a
 * conflicting decision) is a no-op with a warning, the same on every node.
 *
 * The log must keep the PREPARE entry while its row is in the table: the caller holds the log floor
 * at rr_apply_prepared_oldest.
 */
typedef enum rr_txn_outcome {
	RR_TXN_OUTCOME_COMMITTED = 1,
	RR_TXN_OUTCOME_ABORTED = 2
} rr_txn_outcome_t;

typedef struct rr_prepared_info {
	uint64_t index; /* the transaction id */
	uint64_t producer_id;
	uint64_t txn_seq;
	uint64_t prepare_ts_us;
	uint32_t payload_len; /* size of the PREPARE payload in the log */
	uint32_t msg_count;
	uint8_t owner[RR_PRINCIPAL_HASH_BYTES]; /* rr_principal_hash of the preparing client */
} rr_prepared_info_t;

/* A prepared row as the checkpoint stores it. */
typedef struct rr_prepared_row {
	uint64_t index;
	uint64_t producer_id;
	uint64_t txn_seq;
	uint64_t prepare_ts_us;
	uint32_t payload_len;
	uint32_t msg_count;
	uint8_t owner[RR_PRINCIPAL_HASH_BYTES];
} rr_prepared_row_t;

typedef struct rr_decided_row {
	uint64_t index; /* the PREPARE index */
	uint64_t decided_ts_us;
	rr_txn_outcome_t outcome;
	uint8_t owner[RR_PRINCIPAL_HASH_BYTES]; /* rr_principal_hash of the preparing client */
} rr_decided_row_t;

/*
 * Seed the tables from the checkpoint, before the first rr_apply_entry. Rows are in ascending index
 * order. RR_ERR_INVALID for a row with an all-zero owner or an order that is not ascending.
 */
rr_status_t rr_apply_prepared_load(rr_apply_t *a, const rr_prepared_row_t *rows, size_t count);
rr_status_t rr_apply_decided_add(rr_apply_t *a, uint64_t index, uint64_t decided_ts_us,
                                 rr_txn_outcome_t outcome,
                                 const uint8_t owner[RR_PRINCIPAL_HASH_BYTES]);

size_t rr_apply_decided_count(const rr_apply_t *a);
rr_status_t rr_apply_decided_at(const rr_apply_t *a, size_t i, rr_decided_row_t *out);

/*
 * How the apply reads a PREPARE entry. It fills out with exactly len payload bytes of the entry at
 * index, which must be a PREPARE entry. Without it, a COMMIT decision returns RR_ERR_UNIMPL.
 */
typedef struct rr_apply_log_ops {
	rr_status_t (*read_prepare)(void *ctx, uint64_t index, uint8_t *out, size_t len);
	void *ctx;
} rr_apply_log_ops_t;

void rr_apply_set_log_ops(rr_apply_t *a, const rr_apply_log_ops_t *ops);

/* Decided rows older than this (by commit time) are dropped. 0 keeps them for ever. */
void rr_apply_set_decided_retention(rr_apply_t *a, uint64_t retention_us);

size_t rr_apply_prepared_count(const rr_apply_t *a);
uint64_t rr_apply_prepared_bytes(const rr_apply_t *a);

/* RR_OK and the log index of the oldest prepared transaction, or RR_ERR_NOT_FOUND when none. */
rr_status_t rr_apply_prepared_oldest(const rr_apply_t *a, uint64_t *index);

/* The i-th prepared row, oldest first. RR_ERR_NOT_FOUND past the end. */
rr_status_t rr_apply_prepared_at(const rr_apply_t *a, size_t i, rr_prepared_info_t *out);

rr_status_t rr_apply_prepared_find(const rr_apply_t *a, uint64_t index, rr_prepared_info_t *out);

/* RR_OK and *outcome for a transaction decided within the retention window, else NOT_FOUND. */
rr_status_t rr_apply_decided_find(const rr_apply_t *a, uint64_t index, rr_txn_outcome_t *outcome);

/*
 * True when the decided transaction at index was prepared by the principal. False for an id that is
 * not decided, another principal, or a row from an old checkpoint that has no owner.
 */
bool rr_apply_decided_owned_by(const rr_apply_t *a, uint64_t index, const uint8_t *principal,
                               size_t principal_len);

/*
 * The status of the last decision entry applied and its log index (0 for none yet): RR_OK, or
 * RR_ERR_NOT_FOUND when the id was not prepared.
 */
uint64_t rr_apply_decision_result(const rr_apply_t *a, rr_status_t *status);

/*
 * One above the topic id high-water mark, so an id is never reused, also after a topic is deleted.
 * 0 when the ids are used up. A TOPIC_CREATE entry with an id at or below the mark is ignored.
 */
uint32_t rr_apply_next_topic_id(const rr_apply_t *a);

/* The highest topic id ever added. It is saved in the checkpoint and never lowered. */
uint32_t rr_apply_topic_id_hwm(const rr_apply_t *a);

/* Raise the mark, for a checkpoint load. A lower value changes nothing. */
void rr_apply_set_topic_id_hwm(rr_apply_t *a, uint32_t hwm);
rr_status_t rr_apply_topic_next_seq(const rr_apply_t *a, uint32_t topic_id, uint64_t *seq);

/*
 * The next topic sequence that is not yet complete in the segments: every sequence below it can be
 * read. The apply step stores it with release order after it has written an entry. The pointer is
 * valid until the topic is dropped or the apply step is destroyed. NULL for an unknown topic.
 */
const _Atomic uint64_t *rr_apply_topic_visible(const rr_apply_t *a, uint32_t topic_id);

/*
 * The marks of a topic, for a reader on another thread: it gives visible to rr_topic_reader_next as
 * the limit. Retain them before the next entry is applied. NULL for an unknown topic.
 */
rr_topic_marks_t *rr_apply_topic_marks(const rr_apply_t *a, uint32_t topic_id);

/*
 * How many times the apply step has published a visible sequence since it was created. It changes
 * when a reader has new messages. Only the thread that applies entries may call this.
 */
uint64_t rr_apply_visible_epoch(const rr_apply_t *a);

/* RR_OK and a copy of the TOPIC_CREATE config. RR_ERR_NOT_FOUND for an unknown topic or no config.
 */
rr_status_t rr_apply_topic_def(const rr_apply_t *a, uint32_t topic_id, rr_topic_def_t *out);

bool rr_apply_has_topic(const rr_apply_t *a, uint32_t topic_id);

/* The group of a topic, or RR_ERR_NOT_FOUND. */
rr_status_t rr_apply_topic_group(const rr_apply_t *a, uint32_t topic_id, uint32_t *group_id);

/* The largest key plus value of a message of the topic. RR_ERR_NOT_FOUND for an unknown topic. */
rr_status_t rr_apply_topic_max_message(const rr_apply_t *a, uint32_t topic_id, uint32_t *max);

/*
 * DETACH entries cut the old end of a topic (format/detach_payload.h). The apply step raises the
 * first sequence of the topic, then asks the detach op to delete the files of each partition below
 * its floor. A DETACH for an unknown topic, a wrong partition count or a first sequence above the
 * next sequence is a no-op with a warning, the same on every node. The first sequence never goes
 * down. A bad payload returns RR_ERR_CORRUPT.
 *
 * rr_apply_topic_first is the first sequence that can still be delivered, at least 1. The apply
 * step stores it with release order. The pointer is valid until the topic is dropped or the apply
 * step is destroyed. NULL for an unknown topic.
 */
const _Atomic uint64_t *rr_apply_topic_first(const rr_apply_t *a, uint32_t topic_id);

/*
 * A TOPIC_DROP entry (format/drop_payload.h) deletes a topic. It runs only when the id still has
 * the name in the entry: any other entry is a no-op with a warning, the same on every node. In one
 * step the apply removes the topic, its cursor and lease rows and the ACL rules whose topic pattern
 * is exactly its name, aborts every prepared transaction that names it (a transaction with several
 * topics is aborted whole) and calls the drop op; drop_files follows once the writers of the topic
 * passed the entry. The id stays below the high-water mark, so it is
 * never used again. A COMMIT or PREPARE after the drop that names the topic is a no-op with a
 * warning. The visible and first-sequence atomics of the topic stay allocated until the apply is
 * destroyed, so a reader on another thread never reads freed memory. A group with no topic left
 * leaves the group table in the same step.
 */

/*
 * Remove a topic of a group that is being deleted, with no log entry: the drop op runs, then
 * drop_files, prepared transactions stay. An unknown topic is a no-op. After rr_apply_store_stop
 * and rr_apply_writers_stop. Apply thread only.
 */
void rr_apply_topic_remove(rr_apply_t *a, uint32_t topic_id);

/*
 * How many prepared transactions have a message for the topic. Reads each PREPARE entry through the
 * log ops, so it costs one read per prepared transaction. Apply thread only. RR_ERR_UNIMPL when a
 * row exists and there are no log ops.
 */
rr_status_t rr_apply_prepared_topic_count(rr_apply_t *a, uint32_t topic_id, size_t *count);

/* The topics in id order, for a task that visits all of them. Apply thread only. */
size_t rr_apply_topic_count(const rr_apply_t *a);
uint32_t rr_apply_topic_id_at(const rr_apply_t *a, size_t index);

#endif
