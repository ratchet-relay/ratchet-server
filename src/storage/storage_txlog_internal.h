/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_STORAGE_TXLOG_INTERNAL_H
#define RR_STORAGE_TXLOG_INTERNAL_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/format/synced_mark.h"
#include "ratchet/storage/txlog.h"
#include "storage_scan_internal.h"

#define TXLOG_PATH_MAX 512u
#define TXLOG_DIR_MAX 480u
/* The log keeps the file offset of every 32nd entry. A read walks at most 31 block headers. */
#define TXLOG_INDEX_STRIDE 32u
/* The first size of the write buffer. It doubles on demand, so an idle log stays small. */
#define TXLOG_WRITE_FIRST_BYTES (64u * 1024u)
/* Entries are batched in one buffer up to this size, then written. */
#define TXLOG_WRITE_BATCH_BYTES (1024u * 1024u)
/* A buffer that grew beyond this for a large entry is freed after the append. */
#define TXLOG_WRITE_KEEP_BYTES (4u * 1024u * 1024u)
#define TXLOG_MARK_NAME "synced.mta"

typedef struct txlog_file {
	uint64_t first_index;
	uint64_t count;
	uint64_t size; /* bytes written to the file */
	rr_file_t file;
	rr_file_header_t hdr;
	rr_aead_t *aead;
	uint64_t *offsets; /* file offset of entry first_index + i * TXLOG_INDEX_STRIDE */
	size_t offsets_len;
	size_t offsets_cap;
	bool dirty;
} txlog_file_t;

/* Owner: the thread that appends. */
struct rr_txlog {
	char dir[TXLOG_PATH_MAX];
	uint32_t group_id;
	uint64_t file_bytes;
	uint64_t synced_through;
	uint8_t kek[RR_KEY_BYTES];
	bool encrypted;
	txlog_file_t *files; /* ascending by first_index, the last one takes appends */
	size_t nfiles;
	_Atomic size_t shown_files; /* nfiles for readers on other threads */
	size_t files_cap;
	uint64_t first_index;
	uint64_t last_index;
	uint64_t last_term;
	uint64_t synced_index;
	rr_file_t mark_file; /* synced.mta, opened at the first mark write */
	uint64_t mark_seq;
	uint64_t marked_index;
	uint64_t marked_committed; /* at most marked_index */
	bool dir_dirty;
	bool broken;
	uint8_t *wbuf;
	size_t wbuf_cap;
	bool cur_valid; /* the offset of entry cur_index in file cur_file, for in-order reads */
	size_t cur_file;
	uint64_t cur_index;
	uint64_t cur_off;
#ifdef RR_TEST_HOOKS
	_Atomic bool test_full; /* any thread: new files find the disk full */
#endif
};

rr_status_t rr_txlog_file_path(const char *dir, uint64_t first_index, char *out, size_t cap);

/* A log file is "log-" and 20 digits and ".bin". False for any other name in the folder. */
bool rr_txlog_name_parse(const char *name, uint64_t *first);

/* RR_ERR_CORRUPT when the block is longer than the largest entry. Check before allocating. */
rr_status_t rr_txlog_check_block_len(const rr_block_header_t *h);

/*
 * Make a new empty file that starts at first_index and add it as the active file. base_term is the
 * term of entry first_index - 1 (0 for a file that follows an entry of the log).
 */
rr_status_t rr_txlog_file_create(rr_txlog_t *log, uint64_t first_index, uint64_t base_term);

/*
 * Open an existing file, check it and add it. is_last allows a torn tail (cut off) and a torn
 * header (the file is removed, and *dropped is set) above log->synced_through. *term and *has_term
 * carry the last term over from the file before and are updated.
 */
rr_status_t rr_txlog_file_load(rr_txlog_t *log, uint64_t first_index, bool is_last, uint64_t *term,
                               bool *has_term, bool *dropped);

void rr_txlog_file_free(txlog_file_t *f);

/* Remember the offset of the next entry. Call once per entry, in order, before count grows. */
rr_status_t rr_txlog_file_note(txlog_file_t *f, uint64_t off);

/* The file offset of an entry that the file holds. */
rr_status_t rr_txlog_file_locate(rr_txlog_t *log, size_t file_idx, uint64_t index, uint64_t *off);

rr_status_t rr_txlog_check_entry(rr_block_scan_t *s, const rr_block_header_t *h,
                                 const uint8_t *records, size_t len);

/* Write the mark down to index, and sync it, when it is above. Call before entries are cut. */
rr_status_t rr_txlog_mark_lower(rr_txlog_t *log, uint64_t index);
/* The current slot of the synced mark in dir, all zero when there is none. */
rr_status_t rr_txlog_mark_read(const char *dir, uint32_t group_id, rr_synced_mark_t *out);

/* Remove files[idx] from disk and from the list. */
rr_status_t rr_txlog_file_remove(rr_txlog_t *log, size_t idx);

#endif
