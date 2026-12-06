/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <string.h>

#include "ext_manager_internal.h"
#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"

static struct gc_entry *find_entry(ext_slot_t *s, const char *name)
{
	for (size_t i = 0; i < s->gcache_count; i++) {
		if (strcmp(s->gcache[i].name, name) == 0) {
			return &s->gcache[i];
		}
	}

	return NULL;
}

static void drop_entry(ext_slot_t *s, struct gc_entry *e)
{
	rr_ext_cell_close(s, e->cell);
	*e = s->gcache[--s->gcache_count];
	memset(&s->gcache[s->gcache_count], 0, sizeof(s->gcache[0]));
}

/* The code of a file call for a failure of the cell code. */
static int cell_code(int rc)
{
	return rc == RR_EXT_CELL_NOMEM ? RR_EXT_FILE_NOMEM : RR_EXT_FILE_IO;
}

/* Read the file of this node into a new cell. The caller holds gc_mu. */
static int open_entry(ext_slot_t *s, const rr_hooks_file_ops_t *ops, const char *name)
{
	uint8_t *buf = NULL;
	size_t n = 0;
	uint32_t version = 0;

	if (s->gcache_count == RR_EXT_GCACHE_MAX) {
		return RR_EXT_FILE_LIMIT;
	}

	int rc = ops->load(ops->ctx, s->name, name, &buf, &n, &version);

	if (rc != 0 && rc != RR_EXT_FILE_NOT_FOUND) {
		return rc;
	}

	rr_ext_cell_t *cell = rr_ext_cell_open(s);

	if (cell == NULL) {
		rr_free(buf);
		return RR_EXT_FILE_NOMEM;
	}

	int set = rr_ext_cell_set(s, cell, buf, n, version, rc == RR_EXT_FILE_NOT_FOUND);

	rr_free(buf);

	if (set != 0) {
		rr_ext_cell_close(s, cell);
		return cell_code(set);
	}

	struct gc_entry *e = &s->gcache[s->gcache_count++];

	memset(e, 0, sizeof(*e));
	memcpy(e->name, name, strlen(name));
	e->cell = cell;
	return 0;
}

static int file_pin_global(void *host_ctx, const char *name, const void **data, size_t *len,
                           uint32_t *version, rr_ext_version_t **pin)
{
	ext_slot_t *s = host_ctx;
	const rr_hooks_file_ops_t *ops = rr_ext_gfile_ops();

	if (!rr_ext_file_name_valid(name) || ops == NULL || data == NULL || len == NULL ||
	    version == NULL || pin == NULL || !s->gc_mu_ready || rr_mutex_lock(&s->gc_mu) != RR_OK) {
		return RR_EXT_FILE_INVALID;
	}

	*pin = NULL;

	struct gc_entry *e = find_entry(s, name);
	int rc = e != NULL ? 0 : open_entry(s, ops, name);

	if (rc == 0) {
		e = find_entry(s, name);

		bool absent = false;
		rr_ext_version_t *v = rr_ext_cell_get(s, e->cell, data, len, version, &absent);

		if (v == NULL) {
			rc = RR_EXT_FILE_IO;
		} else if (absent) {
			rr_ext_cell_unpin(s, v);
			rc = RR_EXT_FILE_NOT_FOUND;
		} else {
			*pin = v;
		}
	}

	rr_mutex_unlock(&s->gc_mu);
	return rc;
}

void rr_ext_gcache_refresh(ext_slot_t *s, const rr_ext_file_change_event_t *ev)
{
	if (!s->gc_mu_ready || rr_mutex_lock(&s->gc_mu) != RR_OK) {
		return;
	}

	struct gc_entry *e = find_entry(s, ev->name);

	if (e != NULL) {
		const void *d = NULL;
		size_t n = 0;
		uint32_t have = 0;
		rr_ext_version_t *v = rr_ext_cell_get(s, e->cell, &d, &n, &have, NULL);

		if (v != NULL) {
			rr_ext_cell_unpin(s, v);
		}

		/* A pin that raced the change may have read the new file already: keep the newer copy. */
		if (v == NULL || ev->version > have) {
			int rc = rr_ext_cell_set(s, e->cell, ev->data, ev->data_bytes, ev->version,
			                         ev->removed != 0);

			/* No copy now: forget the entry, so that the next pin reads the file again. */
			if (rc != 0) {
				RR_LOG_WARN("cannot keep the copy of a replicated file, status %d (extension = %s, "
				            "file = %s)",
				            rc, s->name, ev->name);
				drop_entry(s, e);
			}
		}
	}

	rr_mutex_unlock(&s->gc_mu);
}

void rr_ext_gcache_init(ext_slot_t *s)
{
	s->gc_mu_ready = rr_mutex_init(&s->gc_mu) == RR_OK;
}

void rr_ext_gcache_destroy(ext_slot_t *s)
{
	if (!s->gc_mu_ready) {
		return;
	}

	while (s->gcache_count > 0) {
		drop_entry(s, &s->gcache[0]);
	}

	rr_mutex_destroy(&s->gc_mu);
	s->gc_mu_ready = false;
}

void rr_ext_gcache_fill(rr_ext_host_t *host)
{
	host->file_pin_global = file_pin_global;
}
