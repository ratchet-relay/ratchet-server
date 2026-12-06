/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/clock.h"
#include "ratchet/storage/extfile.h"
#include "server_client_internal.h"

static int file_code(rr_status_t st)
{
	switch (st) {
		case RR_OK:
			return 0;
		case RR_ERR_DENIED:
			return RR_EXT_FILE_NOT_LEADER;
		case RR_ERR_CONFLICT:
			return RR_EXT_FILE_CONFLICT;
		case RR_ERR_LIMIT:
			return RR_EXT_FILE_TOO_BIG;
		case RR_ERR_NOSPACE:
			return RR_EXT_FILE_QUOTA;
		case RR_ERR_TIMEOUT:
		case RR_ERR_NOMEM:
			return RR_EXT_FILE_BUSY;
		case RR_ERR_NOT_FOUND:
			return RR_EXT_FILE_NOT_FOUND;
		case RR_ERR_INVALID:
			return RR_EXT_FILE_INVALID;
		default:
			return RR_EXT_FILE_IO;
	}
}

/* The leader checks the quota before it proposes. Apply never does, so the nodes cannot diverge. */
static rr_status_t quota_check(const struct rr_server *srv, const rr_srvext_propose_t *p)
{
	uint64_t quota = 0;
	uint64_t used = 0;

	if (!rr_hooks_ext_global_quota(p->ext, &quota)) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_extfile_used(srv->cluster.files_dir, p->ext, p->file, &used);

	if (st != RR_OK) {
		return st;
	}

	return used > quota || p->len > quota - used ? RR_ERR_NOSPACE : RR_OK;
}

/*
 * Raft thread. Propose the file change and wait in cl_pending, like a blob change. Any answer other
 * than a proposal that waits completes the request.
 */
void rr_srvextfile_propose(struct rr_server *srv, client_req_t *req)
{
	rr_srvext_propose_t *p = req->propose;
	rr_server_extfile_spec_t spec = {.ext = p->ext,
	                                 .name = p->file,
	                                 .expected_version = p->expected_version,
	                                 .data = p->blob,
	                                 .len = p->len,
	                                 .remove = p->remove};
	uint64_t now = 0;

	if (rr_srvcl_pending_busy(srv, req)) {
		return;
	}

	rr_status_t st = RR_OK;

	if (!p->remove && p->len > 0) {
		st = rr_consensus_is_leader(srv->cluster.consensus) ? quota_check(srv, p) : RR_ERR_DENIED;
	}

	if (st == RR_OK) {
		st = rr_server_ext_file_propose(srv, &spec, &req->index);
	}

	if (st == RR_OK && rr_clock_monotonic_us(&now) != RR_OK) {
		st = RR_ERR_IO;
	}

	if (st != RR_OK) {
		p->status = file_code(st);
		rr_srvcl_complete(srv, req);
		return;
	}

	req->deadline_us = now + CLIENT_PENDING_US;
	srv->cl_pending = req;
}

/* Raft thread. The entry is applied: it worked when the file now has the version that it made. */
void rr_srvextfile_answer(struct rr_server *srv, client_req_t *req)
{
	rr_srvext_propose_t *p = req->propose;
	uint32_t version = 0;

	rr_status_t st = rr_extfile_version(srv->cluster.files_dir, p->ext, p->file, &version);
	bool present = false;

	if (st == RR_OK && p->remove) {
		uint32_t v = 0;
		uint8_t *data = NULL;
		size_t len = 0;

		st = rr_extfile_read(srv->cluster.files_dir, p->ext, p->file, &v, rr_server_files_kek(srv),
		                     &data, &len);
		present = st == RR_OK;
		st = st == RR_ERR_NOT_FOUND ? RR_OK : st;
		rr_free(data);
	}

	if (st != RR_OK) {
		p->status = RR_EXT_FILE_IO;
	} else if (p->remove ? !present && version >= p->expected_version
	                     : version == p->expected_version + 1u) {
		p->new_version = version;
		p->status = 0;
	} else {
		p->status = RR_EXT_FILE_CONFLICT;
	}
}

/* Client thread, inside a handler or on a thread of the host: hand the change to the Raft thread.
 */
static int client_write(void *ctx, const char *ext, const char *name, uint32_t expected_version,
                        const uint8_t *data, size_t len, bool remove, uint32_t *new_version)
{
	rr_srvext_propose_t p = {.ext = ext,
	                         .file = name,
	                         .expected_version = expected_version,
	                         .blob = data,
	                         .len = len,
	                         .remove = remove,
	                         .status = RR_EXT_FILE_BUSY};
	rr_net_client_reply_t *reply = rr_alloc(RR_MEM_EXT, sizeof(*reply));
	client_req_t req = {0};

	if (reply == NULL) {
		return RR_EXT_FILE_BUSY;
	}

	memset(reply, 0, sizeof(*reply));
	req.type = RR_SRVCL_EXT_FILE;
	req.reply = reply;
	req.propose = &p;
	rr_srvcl_submit(ctx, &req, 0);
	rr_free(reply);

	if (p.status == 0) {
		*new_version = p.new_version;
	}

	return p.status;
}

/* Any thread but the Raft thread: the local copy is a file that is replaced atomically. */
static int client_load(void *ctx, const char *ext, const char *name, uint8_t **data, size_t *len,
                       uint32_t *version)
{
	rr_status_t st = rr_server_ext_file_get(ctx, ext, name, version, data, len);

	/* No file: the version is what a create must pass, 0 or the marker that a remove left. */
	if (st == RR_ERR_NOT_FOUND) {
		rr_status_t vst =
		    rr_extfile_version(((struct rr_server *) ctx)->cluster.files_dir, ext, name, version);

		return vst == RR_OK ? RR_EXT_FILE_NOT_FOUND : file_code(vst);
	}

	return st == RR_OK ? 0 : file_code(st);
}

void rr_srvextfile_ops_set(struct rr_server *srv)
{
	srv->file_ops.write = client_write;
	srv->file_ops.load = client_load;
	srv->file_ops.ctx = srv;
	rr_hooks_set_file_ops(&srv->file_ops);
}

void rr_srvextfile_ops_clear(struct rr_server *srv)
{
	rr_hooks_set_file_ops(NULL);
	memset(&srv->file_ops, 0, sizeof(srv->file_ops));
}
