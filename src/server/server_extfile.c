/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/format/ext_payload.h"
#include "ratchet/format/extfile_payload.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/server/server.h"
#include "ratchet/storage/extfile.h"
#include "server_state_internal.h"

const uint8_t *rr_server_files_kek(const struct rr_server *srv)
{
	return srv->has_kek ? srv->kek : NULL;
}

rr_status_t rr_server_ext_file_version(void *ctx, const char *ext, const char *name,
                                       uint32_t *version)
{
	struct rr_server *srv = ctx;

	return rr_extfile_version(srv->cluster.files_dir, ext, name, version);
}

rr_status_t rr_server_ext_file_write(void *ctx, const char *ext, const char *name, uint32_t version,
                                     const uint8_t *data, size_t len)
{
	struct rr_server *srv = ctx;

	return rr_extfile_write(srv->cluster.files_dir, ext, name, version, rr_server_files_kek(srv),
	                        data, len);
}

rr_status_t rr_server_ext_file_remove(void *ctx, const char *ext, const char *name)
{
	struct rr_server *srv = ctx;

	return rr_extfile_remove(srv->cluster.files_dir, ext, name);
}

rr_status_t rr_server_ext_file_get(const rr_server_t *srv, const char *ext, const char *name,
                                   uint32_t *version, uint8_t **data, size_t *len)
{
	if (ext == NULL || name == NULL || version == NULL || data == NULL || len == NULL) {
		return RR_ERR_INVALID;
	}

	return rr_extfile_read(srv->cluster.files_dir, ext, name, version, rr_server_files_kek(srv),
	                       data, len);
}

/*
 * The slot for a change of this file: the slot of an earlier change that is applied now, or a free
 * one. NULL when this file has a change that waits (the expected-version guard needs it applied
 * first), or when every slot waits for another file.
 */
static rr_srv_extfile_slot_t *file_slot(struct rr_server *srv, const char *ext, const char *name)
{
	uint64_t applied = rr_consensus_applied_index(srv->cluster.consensus);
	size_t free_slot = RR_SERVER_EXTFILE_PENDING_MAX;

	for (size_t i = 0; i < RR_SERVER_EXTFILE_PENDING_MAX; i++) {
		bool waits = srv->extfile_pending[i].index > applied;

		if (waits && strcmp(srv->extfile_pending[i].ext, ext) == 0 &&
		    strcmp(srv->extfile_pending[i].name, name) == 0) {
			return NULL;
		}

		if (!waits && free_slot == RR_SERVER_EXTFILE_PENDING_MAX) {
			free_slot = i;
		}
	}

	return free_slot == RR_SERVER_EXTFILE_PENDING_MAX ? NULL : &srv->extfile_pending[free_slot];
}

static rr_status_t fill_payload(void *ctx, uint8_t *out, size_t len)
{
	size_t written = 0;
	rr_status_t st = rr_extfile_change_encode(ctx, out, &written);

	return st == RR_OK && written != len ? RR_ERR_INVALID : st;
}

rr_status_t rr_server_ext_file_propose(rr_server_t *srv, const rr_server_extfile_spec_t *spec,
                                       uint64_t *index)
{
	rr_extfile_change_t change;
	uint32_t version = 0;

	*index = 0;

	if (!rr_consensus_is_leader(srv->cluster.consensus)) {
		return RR_ERR_DENIED;
	}

	if (spec == NULL || spec->ext == NULL || spec->name == NULL || strlen(spec->ext) >= 64u ||
	    strlen(spec->name) > RR_EXTFILE_NAME_MAX) {
		return RR_ERR_INVALID;
	}

	if (spec->len > RR_EXTFILE_MAX_BYTES) {
		return RR_ERR_LIMIT;
	}

	memset(&change, 0, sizeof(change));
	change.op = spec->remove ? RR_EXTFILE_OP_REMOVE : RR_EXTFILE_OP_WRITE;
	change.expected_version = spec->expected_version;
	memcpy(change.ext, spec->ext, strlen(spec->ext));
	memcpy(change.name, spec->name, strlen(spec->name));
	change.data = spec->data;
	change.len = (uint32_t) spec->len;

	size_t size = rr_extfile_change_size(&change);

	if (size == 0) {
		return RR_ERR_INVALID;
	}

	rr_srv_extfile_slot_t *slot = file_slot(srv, spec->ext, spec->name);

	if (slot == NULL) {
		return RR_ERR_TIMEOUT;
	}

	rr_status_t st = rr_extfile_version(srv->cluster.files_dir, spec->ext, spec->name, &version);

	if (st != RR_OK) {
		return st;
	}

	if (version != spec->expected_version) {
		return RR_ERR_CONFLICT;
	}

	if (rr_server_queue_room(srv) == 0) {
		return RR_ERR_NOMEM;
	}

	st = rr_consensus_propose(srv->cluster.consensus, RR_TXLOG_EXT_FILE, size, fill_payload,
	                          &change, index);

	if (st != RR_OK) {
		*index = 0;
		return st;
	}

	memset(slot, 0, sizeof(*slot));
	memcpy(slot->ext, spec->ext, strlen(spec->ext));
	memcpy(slot->name, spec->name, strlen(spec->name));
	slot->index = *index;
	return RR_OK;
}
