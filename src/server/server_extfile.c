#include <string.h>

#include "format/ext_payload.h"
#include "format/extfile_payload.h"
#include "format/txlog_entry.h"
#include "server/server.h"
#include "server_state_internal.h"
#include "storage/extfile.h"

rr_status_t rr_server_ext_file_version(void *ctx, const char *ext, const char *name,
                                       uint32_t *version)
{
	struct rr_server *srv = ctx;

	return rr_extfile_version(srv->cfg.global.datadir, ext, name, version);
}

rr_status_t rr_server_ext_file_write(void *ctx, const char *ext, const char *name, uint32_t version,
                                     const uint8_t *data, size_t len)
{
	struct rr_server *srv = ctx;

	return rr_extfile_write(srv->cfg.global.datadir, ext, name, version, data, len);
}

rr_status_t rr_server_ext_file_remove(void *ctx, const char *ext, const char *name)
{
	struct rr_server *srv = ctx;

	return rr_extfile_remove(srv->cfg.global.datadir, ext, name);
}

rr_status_t rr_server_ext_file_get(const rr_server_t *srv, const char *ext, const char *name,
                                   uint32_t *version, uint8_t **data, size_t *len)
{
	if (ext == NULL || name == NULL || version == NULL || data == NULL || len == NULL) {
		return RR_ERR_INVALID;
	}

	return rr_extfile_read(srv->cfg.global.datadir, ext, name, version, data, len);
}

static bool file_pending(const struct rr_server *srv)
{
	return srv->extfile_index > rr_consensus_applied_index(srv->consensus);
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

	if (!rr_consensus_is_leader(srv->consensus)) {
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

	if (file_pending(srv)) {
		return RR_ERR_TIMEOUT;
	}

	rr_status_t st = rr_extfile_version(srv->cfg.global.datadir, spec->ext, spec->name, &version);

	if (st != RR_OK) {
		return st;
	}

	if (version != spec->expected_version) {
		return RR_ERR_CONFLICT;
	}

	if (rr_server_queue_room(srv) == 0) {
		return RR_ERR_NOMEM;
	}

	st =
	    rr_consensus_propose(srv->consensus, RR_TXLOG_EXT_FILE, size, fill_payload, &change, index);

	if (st != RR_OK) {
		*index = 0;
		return st;
	}

	srv->extfile_index = *index;
	return RR_OK;
}
