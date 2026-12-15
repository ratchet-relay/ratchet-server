/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/format/synced_mark.h"
#include "ratchet/platform/dir.h"
#include "storage_txlog_internal.h"

static rr_status_t mark_path(const char *dir, char *out, size_t cap)
{
	int n = snprintf(out, cap, "%s/%s", dir, TXLOG_MARK_NAME);

	return n > 0 && (size_t) n < cap ? RR_OK : RR_ERR_INVALID;
}

static bool all_zero(const uint8_t *p, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (p[i] != 0) {
			return false;
		}
	}

	return true;
}

/* A slot that was never written is zero. Two bad slots that are not zero are damage. */
static rr_status_t pick_slot(const uint8_t raw[RR_SYNCED_MARK_FILE_BYTES], uint32_t group_id,
                             rr_synced_mark_t *out)
{
	rr_synced_mark_t best = {0};
	size_t bad = 0;

	for (size_t i = 0; i < RR_SYNCED_MARK_SLOTS; i++) {
		const uint8_t *slot = raw + i * RR_SYNCED_MARK_SLOT_BYTES;
		rr_synced_mark_t m;

		if (rr_synced_mark_decode(slot, &m) != RR_OK) {
			bad += all_zero(slot, RR_SYNCED_MARK_SLOT_BYTES) ? 0u : 1u;
			continue;
		}

		if (m.group_id != group_id) {
			return RR_ERR_CORRUPT;
		}

		if (m.seq > best.seq) {
			best = m;
		}
	}

	if (bad == RR_SYNCED_MARK_SLOTS) {
		return RR_ERR_CORRUPT;
	}

	*out = best;
	return RR_OK;
}

rr_status_t rr_txlog_mark_read(const char *dir, uint32_t group_id, rr_synced_mark_t *out)
{
	char path[TXLOG_PATH_MAX];
	uint8_t raw[RR_SYNCED_MARK_FILE_BYTES] = {0};
	rr_file_t f = {.fd = -1};
	size_t n = 0;

	*out = (rr_synced_mark_t) {0};

	rr_status_t st = mark_path(dir, path, sizeof(path));

	if (st == RR_OK) {
		st = rr_file_open(path, RR_FILE_READ, &f);
	}

	if (st == RR_ERR_NOT_FOUND) {
		return RR_OK;
	}

	if (st == RR_OK) {
		st = rr_file_pread(&f, raw, sizeof(raw), 0, &n);
		rr_file_close(&f);
	}

	return st == RR_OK ? pick_slot(raw, group_id, out) : st;
}

rr_status_t rr_txlog_mark_load(const char *dir, uint32_t group_id, uint64_t *seq,
                               uint64_t *synced_index)
{
	rr_synced_mark_t m;
	rr_status_t st = rr_txlog_mark_read(dir, group_id, &m);

	*seq = m.seq;
	*synced_index = m.synced_index;
	return st;
}

/* Write the next slot and sync it. The first write after an open also syncs the folder. */
static rr_status_t write_slot(rr_txlog_t *log, uint64_t index, uint64_t committed)
{
	rr_status_t st = RR_OK;

	if (log->mark_file.fd < 0) {
		char path[TXLOG_PATH_MAX];

		st = mark_path(log->dir, path, sizeof(path));

		if (st == RR_OK) {
			st = rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE | RR_FILE_CREATE, &log->mark_file);
		}

		log->dir_dirty = true;
	}

	rr_synced_mark_t m = {.seq = log->mark_seq + 1u,
	                      .synced_index = index,
	                      .committed_index = committed,
	                      .group_id = log->group_id};
	uint8_t slot[RR_SYNCED_MARK_SLOT_BYTES];

	rr_synced_mark_encode(&m, slot);

	if (st == RR_OK) {
		st = rr_file_pwrite(&log->mark_file, slot, sizeof(slot),
		                    (m.seq % RR_SYNCED_MARK_SLOTS) * RR_SYNCED_MARK_SLOT_BYTES);
	}

	if (st == RR_OK) {
		st = rr_file_sync(&log->mark_file);
	}

	if (st == RR_OK && log->dir_dirty) {
		st = rr_dir_sync(log->dir);
		log->dir_dirty = st != RR_OK;
	}

	if (st != RR_OK) {
		log->broken = true;
		return st;
	}

	log->mark_seq = m.seq;
	log->marked_index = index;
	log->marked_committed = committed;
	return RR_OK;
}

static uint64_t committed_target(const rr_txlog_t *log, uint64_t committed)
{
	uint64_t c = committed < log->synced_index ? committed : log->synced_index;

	return c > log->marked_committed ? c : log->marked_committed;
}

bool rr_txlog_mark_due(const rr_txlog_t *log, uint64_t committed)
{
	return log->synced_index > log->marked_index ||
	       committed_target(log, committed) > log->marked_committed;
}

rr_status_t rr_txlog_mark_synced(rr_txlog_t *log, uint64_t committed)
{
	if (log->broken) {
		return RR_ERR_IO;
	}

	if (!rr_txlog_mark_due(log, committed)) {
		return RR_OK;
	}

	return write_slot(log, log->synced_index, committed_target(log, committed));
}

uint64_t rr_txlog_marked_index(const rr_txlog_t *log)
{
	return log->marked_index;
}

uint64_t rr_txlog_marked_committed(const rr_txlog_t *log)
{
	return log->marked_committed;
}

rr_status_t rr_txlog_mark_lower(rr_txlog_t *log, uint64_t index)
{
	if (log->marked_index <= index) {
		return RR_OK;
	}

	return write_slot(log, index, log->marked_committed < index ? log->marked_committed : index);
}
