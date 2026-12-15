/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_FLUSHER_H
#define RR_FLUSHER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/storage/txlog.h"

/*
 * The flusher is the one thread that writes the transaction log of a group. It takes entries that
 * are already encoded, from any number of threads, appends them in submit order, makes each batch
 * durable with one rr_txlog_sync, publishes the synced index, and only then calls done. That is the
 * group commit. It also writes the synced mark of the log, at most mark_interval_ms after a sync or
 * after a noted commit.
 * It does not stamp times and does not decide terms: the proposer does (see stamp.h).
 *
 * A full disk: an APPEND whose new log file finds the disk full (RR_ERR_NOSPACE from
 * rr_txlog_append, the log unchanged) waits; it is tried again every full_retry_ms and after each
 * COMPACT, and done runs when it is written. Every later APPEND is given back while it waits: done
 * with RR_ERR_NOSPACE, nothing written. So is an APPEND whose expected index would leave a gap
 * where an earlier one was given back, until an append is written at that index again: the
 * submitter submits the given-back appends again, in order. READ, READ_RANGE and COMPACT pass the
 * waiting append: a READ of its index answers RR_ERR_NOT_FOUND. A TRUNCATE at or below its index
 * drops it (done with RR_ERR_INVALID) before it cuts the log. Any other append or sync failure is
 * permanent: the log is unusable.
 *
 * Ownership: after rr_flusher_start the flusher thread owns the log. No other thread may use it
 * until rr_flusher_stop returns. A done callback runs on the flusher thread and may read the log.
 * It must be short and must not block or submit.
 */
typedef struct rr_flusher rr_flusher_t;
typedef struct rr_flush_req rr_flush_req_t;

/* st is RR_OK only when the change is durable. RR_ERR_INVALID means nothing was changed. */
typedef void (*rr_flush_done_fn)(rr_flush_req_t *req, rr_status_t st);

/*
 * A request is one of four operations. The flusher runs them in submit order, so a truncate, a
 * read or a compaction sees every earlier append. The batch sync covers appends and truncations.
 */
typedef enum rr_flush_op {
	RR_FLUSH_APPEND = 0,
	RR_FLUSH_TRUNCATE = 1,  /* remove the entries from at_index on, then sync */
	RR_FLUSH_READ = 2,      /* copy the entry at at_index into read_buf */
	RR_FLUSH_COMPACT = 3,   /* delete the log files below at_index (see rr_txlog_compact) */
	RR_FLUSH_READ_RANGE = 4 /* copy the entries from at_index on into read_buf, packed */
} rr_flush_op_t;

struct rr_flush_req {
	rr_flush_op_t op;
	uint8_t kind;     /* APPEND: an rr_txlog_kind_t. READ: set by the flusher */
	uint8_t ext_role; /* APPEND: RR_EXT_ROLE_* of this node in the group, for after_flush */
	uint64_t term;    /* APPEND: the entry term. READ: set by the flusher */
	/* APPEND: the bytes stay valid and unchanged until done runs. */
	const uint8_t *payload;
	uint32_t payload_len; /* APPEND: the size. READ: set by the flusher */
	/* READ_RANGE: entries after the first stop at this many bytes. 0 means read_cap. */
	uint32_t read_limit;
	/* APPEND: the index the proposer expects. 0 skips the check. A mismatch is RR_ERR_INVALID. */
	uint64_t expected_index;
	/* TRUNCATE: the first index to remove. READ: the index to read. COMPACT: the delete floor. */
	uint64_t at_index;
	/* COMPACT: keep at least this many bytes of the newest files. */
	uint64_t retain_bytes;
	/* COMPACT: set by the flusher before done. The size of the log files after the delete. */
	uint64_t log_bytes;
	/* COMPACT: set by the flusher before done. The first index that is still on disk. */
	uint64_t first_index;
	/* READ: the buffer. RR_ERR_INVALID when read_cap is too small, with payload_len set. */
	uint8_t *read_buf;
	uint32_t read_cap;
	/* READ_RANGE: the most entries to copy (in), the entries and bytes copied (out). */
	uint32_t read_max;
	uint32_t read_n;
	uint32_t read_used;
	rr_flush_done_fn done;
	void *ctx;

	/* APPEND: set by the flusher before done. Valid when st is RR_OK. */
	uint64_t index;

	/* Private. The request stays valid until done runs. */
	rr_status_t status;
	rr_flush_req_t *next;
};

typedef struct rr_flusher_config {
	rr_txlog_t *log;
	uint32_t group_id; /* the group of the log, for after_flush */
	/* Longest idle sleep. A lost wake-up delays a request by at most this. 0 means the default. */
	uint32_t idle_poll_ms;
	/*
	 * Longest time between a sync and its synced mark (rr_txlog_mark_synced). 0 marks after every
	 * sync, RR_FLUSHER_MARK_OFF never. A mark is written after the replies of its batch.
	 */
	uint64_t mark_interval_ms;
	/* How often an append that found the disk full is tried again. 0 means the default. */
	uint32_t full_retry_ms;
} rr_flusher_config_t;

#define RR_FLUSHER_POLL_MS_DEFAULT 100u
/* A guess: often enough to resume soon after space is freed, one failed file create per try. */
#define RR_FLUSHER_FULL_RETRY_MS_DEFAULT 1000u
#define RR_FLUSHER_MARK_OFF UINT64_MAX

rr_status_t rr_flusher_start(const rr_flusher_config_t *cfg, rr_flusher_t **out);

/* Safe from any thread. RR_ERR_INVALID once stop has begun. done runs exactly once after RR_OK. */
rr_status_t rr_flusher_submit(rr_flusher_t *f, rr_flush_req_t *req);

/* The last index that is durable. Safe from any thread. */
uint64_t rr_flusher_synced_index(const rr_flusher_t *f);

/*
 * Safe from one thread at a time. index was committed and the log is never cut at or below it: the
 * next synced mark records it, capped at the synced index. The mark never records a lower one.
 */
void rr_flusher_note_committed(rr_flusher_t *f, uint64_t index);

/*
 * Block until the synced index reaches index. RR_ERR_IO after an append or sync failed: the log is
 * then unusable. RR_ERR_NOSPACE at once while appends wait for disk space. Safe from any thread. Do
 * not call it after stop has begun.
 */
rr_status_t rr_flusher_wait_synced(rr_flusher_t *f, uint64_t index);

/* True once an append or sync failed: the log is unusable until it is opened again. Any thread. */
bool rr_flusher_failed(const rr_flusher_t *f);

/* True while appends wait for disk space (see above). Any thread. */
bool rr_flusher_full(const rr_flusher_t *f);

#ifdef RR_TEST_HOOKS
/*
 * Tests only: the next APPEND fails with st and writes nothing; RR_ERR_NOSPACE stays until it is
 * set to RR_OK. Any thread.
 */
void rr_flusher_test_fail_append(rr_flusher_t *f, rr_status_t st);
#endif

/*
 * Blocking forms of TRUNCATE and READ, for one calling thread at a time per call. Any thread may
 * call them, but not the flusher thread. They wait for the flusher, so a caller that already
 * submitted appends gets them after those appends.
 *
 * rr_flusher_read_sync: RR_ERR_NOT_FOUND outside the log, RR_ERR_INVALID when cap is too small
 * (out->payload_len then holds the size). out is set whenever the entry exists.
 */
typedef struct rr_flusher_entry {
	uint8_t kind;
	uint64_t term;
	uint32_t payload_len;
} rr_flusher_entry_t;

/*
 * rr_flusher_read_range_sync: one request reads up to max_entries entries from first on, in index
 * order, and stops at the end of the log, at max_entries, or when the next entry would take the
 * packed bytes past limit (or cap, when that is lower). The first entry is read when it fits in
 * cap, whatever the limit: if it does not fit, the result is RR_ERR_INVALID and *needed holds the
 * bytes it takes. RR_ERR_NOT_FOUND when first is outside the log. On RR_OK the
 * buffer holds *n entries in *used bytes. Walk them with rr_flusher_range_next.
 */
rr_status_t rr_flusher_read_range_sync(rr_flusher_t *f, uint64_t first, uint32_t max_entries,
                                       uint32_t limit, uint8_t *buf, uint32_t cap, uint32_t *n,
                                       uint32_t *used, uint32_t *needed);

/* The next entry of a packed range. False at the end. The payload points into buf. */
bool rr_flusher_range_next(const uint8_t *buf, uint32_t used, uint32_t *pos, rr_flusher_entry_t *e,
                           const uint8_t **payload);

rr_status_t rr_flusher_truncate_sync(rr_flusher_t *f, uint64_t from_index);
rr_status_t rr_flusher_read_sync(rr_flusher_t *f, uint64_t index, uint8_t *buf, uint32_t cap,
                                 rr_flusher_entry_t *out);

/*
 * Flush every request that was submitted, then join the thread and free f. Stop submitting first.
 * An append that waits for disk space gets done with RR_ERR_NOSPACE. The log is not closed. The
 * caller owns it again.
 */
void rr_flusher_stop(rr_flusher_t *f);

#endif
