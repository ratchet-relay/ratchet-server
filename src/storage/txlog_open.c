/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdlib.h>
#include <string.h>

#include "ratchet/core/mem.h"
#include "ratchet/platform/dir.h"
#include "storage_txlog_internal.h"

#define NAME_PREFIX "log-"
#define NAME_SUFFIX ".bin"
#define NAME_DIGITS 20u

typedef struct names {
	uint64_t *v;
	size_t n;
	size_t cap;
} names_t;

/* A log file is "log-" and 20 digits and ".bin". Anything else in the folder is not ours. */
static bool parse_name(const char *name, uint64_t *first)
{
	size_t prefix = strlen(NAME_PREFIX);

	if (strlen(name) != prefix + NAME_DIGITS + strlen(NAME_SUFFIX) ||
	    strncmp(name, NAME_PREFIX, prefix) != 0 ||
	    strcmp(name + prefix + NAME_DIGITS, NAME_SUFFIX) != 0) {
		return false;
	}

	uint64_t v = 0;

	for (size_t i = 0; i < NAME_DIGITS; i++) {
		char c = name[prefix + i];

		if (c < '0' || c > '9' || v > (UINT64_MAX - (uint64_t) (c - '0')) / 10u) {
			return false;
		}

		v = v * 10u + (uint64_t) (c - '0');
	}

	*first = v;
	return v >= 1;
}

static rr_status_t collect(const char *name, void *ctx)
{
	names_t *l = ctx;
	uint64_t first;

	if (!parse_name(name, &first)) {
		return RR_OK;
	}

	if (l->n == l->cap) {
		size_t cap = l->cap == 0 ? 16 : l->cap * 2;
		uint64_t *grown = rr_realloc(RR_MEM_TXLOG, l->v, cap * sizeof(uint64_t));

		if (grown == NULL) {
			return RR_ERR_NOMEM;
		}

		l->v = grown;
		l->cap = cap;
	}

	l->v[l->n++] = first;
	return RR_OK;
}

static int compare_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *) a;
	uint64_t y = *(const uint64_t *) b;

	return x < y ? -1 : (x > y ? 1 : 0);
}

static rr_status_t load_all(rr_txlog_t *log, const uint64_t *firsts, size_t n)
{
	uint64_t term = 0;
	bool has_term = false;

	for (size_t i = 0; i < n; i++) {
		bool dropped;
		rr_status_t st = rr_txlog_file_load(log, firsts[i], i + 1 == n, &term, &has_term, &dropped);

		if (st != RR_OK) {
			return st;
		}

		if (dropped) {
			continue;
		}

		if (log->nfiles > 1) {
			const txlog_file_t *prev = &log->files[log->nfiles - 2];
			const txlog_file_t *cur = &log->files[log->nfiles - 1];

			if (cur->first_index != prev->first_index + prev->count) {
				return RR_ERR_CORRUPT;
			}
		}
	}

	log->last_term = term;
	return RR_OK;
}

static void set_bounds(rr_txlog_t *log)
{
	if (log->nfiles == 0) {
		log->first_index = 1;
		log->last_index = 0;
		return;
	}

	const txlog_file_t *last = &log->files[log->nfiles - 1];

	log->first_index = log->files[0].first_index;
	log->last_index = last->first_index + last->count - 1;
}

rr_status_t rr_txlog_open(const rr_txlog_config_t *cfg, rr_txlog_t **out)
{
	if (cfg == NULL || cfg->dir == NULL || out == NULL || strlen(cfg->dir) > TXLOG_DIR_MAX) {
		return RR_ERR_INVALID;
	}

	rr_txlog_t *log = RR_NEW(RR_MEM_TXLOG, rr_txlog_t);

	if (log == NULL) {
		return RR_ERR_NOMEM;
	}

	names_t names = {NULL, 0, 0};

	memcpy(log->dir, cfg->dir, strlen(cfg->dir) + 1);
	log->group_id = cfg->group_id;
	log->file_bytes = cfg->file_bytes != 0 ? cfg->file_bytes : RR_TXLOG_FILE_BYTES_DEFAULT;
	log->synced_through = cfg->synced_through;
	log->mark_file.fd = -1;

	if (cfg->kek != NULL) {
		memcpy(log->kek, cfg->kek, RR_KEY_BYTES);
		log->encrypted = true;
	}

	rr_status_t st = rr_dir_create(log->dir);

	rr_synced_mark_t mark = {0};

	if (st == RR_OK) {
		st = rr_txlog_mark_read(log->dir, log->group_id, &mark);
		log->mark_seq = mark.seq;
		log->marked_index = mark.synced_index;
		log->marked_committed = mark.committed_index;
	}

	if (st == RR_OK && log->marked_index > log->synced_through) {
		log->synced_through = log->marked_index;
	}

	if (st == RR_OK) {
		st = rr_dir_list(log->dir, collect, &names);
	}

	if (st == RR_OK && names.n > 0) {
		qsort(names.v, names.n, sizeof(uint64_t), compare_u64);
	}

	if (st == RR_OK) {
		st = load_all(log, names.v, names.n);
	}

	if (st == RR_OK && log->nfiles > 0) {
		st = rr_file_prealloc(&log->files[log->nfiles - 1].file, log->file_bytes);
	}

	if (st == RR_OK) {
		set_bounds(log);
		st = log->last_index < log->marked_index ? RR_ERR_CORRUPT : RR_OK;
	}

	if (st == RR_OK) {
		log->dir_dirty = true;
		st = rr_txlog_sync(log);
	}

	rr_free(names.v);

	if (st != RR_OK) {
		rr_txlog_close(log);
		return st;
	}

	*out = log;
	return RR_OK;
}
