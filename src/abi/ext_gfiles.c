/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "ext_manager_internal.h"
#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"

static _Atomic(const rr_hooks_file_ops_t *) g_ops;

void rr_hooks_set_file_ops(const rr_hooks_file_ops_t *ops)
{
	atomic_store_explicit(&g_ops, ops, memory_order_release);
}

const rr_hooks_file_ops_t *rr_ext_gfile_ops(void)
{
	return atomic_load_explicit(&g_ops, memory_order_acquire);
}

static uint64_t quota_of(const ext_slot_t *s)
{
	uint64_t sum = 0;

	for (size_t i = 0; i < s->setting_count; i++) {
		if ((s->settings[i].flags & RR_EXT_SETTING_DISK_GLOBAL) != 0) {
			sum += s->settings[i].num;
		}
	}

	return sum;
}

bool rr_hooks_ext_global_quota(const char *name, uint64_t *bytes)
{
	const struct rr_ext_manager *m = rr_hooks_manager();
	size_t n = m != NULL ? atomic_load_explicit(&m->published, memory_order_acquire) : 0;

	for (size_t i = 0; name != NULL && i < n; i++) {
		if (strcmp(m->slots[i].name, name) == 0) {
			*bytes = quota_of(&m->slots[i]);
			return true;
		}
	}

	return false;
}

/* A handler or a thread of the host may wait for the commit. The Raft thread may not. */
static int check_call(const ext_slot_t *s, const char *name, const rr_hooks_file_ops_t **ops)
{
	if (!rr_ext_in_handler(s) && !rr_ext_in_worker(s)) {
		return RR_EXT_FILE_CONTEXT;
	}

	*ops = atomic_load_explicit(&g_ops, memory_order_acquire);

	if (*ops == NULL || !rr_ext_file_name_valid(name)) {
		return RR_EXT_FILE_INVALID;
	}

	return 0;
}

static int file_write_global(void *host_ctx, const char *name, uint32_t expected_version,
                             const void *data, size_t len, uint32_t *new_version)
{
	ext_slot_t *s = host_ctx;
	const rr_hooks_file_ops_t *ops = NULL;
	uint32_t version = 0;
	int rc = check_call(s, name, &ops);

	if (rc != 0) {
		return rc;
	}

	if ((len != 0 && data == NULL) || new_version == NULL) {
		return RR_EXT_FILE_INVALID;
	}

	if (len > RR_EXT_FILE_GLOBAL_MAX) {
		return RR_EXT_FILE_TOO_BIG;
	}

	if (len > quota_of(s)) {
		return RR_EXT_FILE_QUOTA;
	}

	rc = ops->write(ops->ctx, s->name, name, expected_version, data, len, false, &version);

	if (rc == 0) {
		*new_version = version;
	}

	return rc;
}

static int file_remove_global(void *host_ctx, const char *name, uint32_t expected_version,
                              uint32_t *new_version)
{
	ext_slot_t *s = host_ctx;
	const rr_hooks_file_ops_t *ops = NULL;
	uint32_t version = 0;
	int rc = check_call(s, name, &ops);

	if (rc != 0) {
		return rc;
	}

	if (new_version == NULL) {
		return RR_EXT_FILE_INVALID;
	}

	rc = ops->write(ops->ctx, s->name, name, expected_version, NULL, 0, true, &version);

	if (rc == 0) {
		*new_version = version;
	}

	return rc;
}

static int file_load_global(void *host_ctx, const char *name, void **data, size_t *len,
                            uint32_t *version)
{
	ext_slot_t *s = host_ctx;
	/* A read needs no commit, so it has no context rule. */
	const rr_hooks_file_ops_t *ops = atomic_load_explicit(&g_ops, memory_order_acquire);
	uint8_t *buf = NULL;
	size_t n = 0;
	uint32_t v = 0;

	if (!rr_ext_file_name_valid(name) || ops == NULL || data == NULL || len == NULL ||
	    version == NULL) {
		return RR_EXT_FILE_INVALID;
	}

	int rc = ops->load(ops->ctx, s->name, name, &buf, &n, &v);

	if (rc == 0) {
		*data = buf;
		*len = n;
	}

	if (rc == 0 || rc == RR_EXT_FILE_NOT_FOUND) {
		*version = v;
	}

	return rc;
}

void rr_ext_gfiles_fill(rr_ext_host_t *host)
{
	host->file_write_global = file_write_global;
	host->file_remove_global = file_remove_global;
	host->file_load_global = file_load_global;
}
