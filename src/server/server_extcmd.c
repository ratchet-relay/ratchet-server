/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/acl.h"
#include "ratchet/format/ext_payload.h"
#include "ratchet/storage/extblob.h"
#include "server_client_internal.h"
#include "server_clock_internal.h"

_Static_assert(RR_EXT_ACTION_CONSUME == RR_ACL_CONSUME, "the API action is the ACL action");
_Static_assert(RR_EXT_ACTION_ADMIN == RR_ACL_ADMIN, "the API action is the ACL action");
_Static_assert(RR_NET_CLIENT_REPLY_MAX >= RR_NET_EXT_COMMAND_OK_FIXED + RR_NET_EXT_TEXT_BYTES,
               "an error reply fits the reply array");

static bool topic_has_ext(struct rr_server *srv, const char *topic, const char *ext, bool *exists)
{
	rr_apply_t *a = srv->cluster.replay.apply;
	rr_topic_def_t def = {0};
	uint32_t topic_id = 0;

	*exists = rr_apply_find_topic_name(a, topic, &topic_id) == RR_OK &&
	          rr_apply_topic_def(a, topic_id, &def) == RR_OK;

	for (size_t i = 0; *exists && i < def.ext_count; i++) {
		if (strcmp(def.exts[i].name, ext) == 0) {
			return true;
		}
	}

	return false;
}

/*
 * Raft thread. The right is checked before the topic is looked up, so a client cannot find out
 * which topics exist. A request that passes is not run here: the client thread runs the handler,
 * which may block, and the Raft thread must not.
 */
void rr_srvextcmd_check(struct rr_server *srv, client_req_t *req)
{
	rr_net_ext_command_t m;
	rr_ext_command_info_t info;

	if (rr_net_ext_command_decode(req->body, req->len, &m) != RR_OK) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_BAD_REQUEST);
	} else if (rr_hooks_command_find(m.ext, m.op, &info) != RR_OK) {
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_EXT_UNKNOWN_OP);
	} else if ((info.scope == RR_EXT_CMD_TOPIC) == (m.topic[0] == '\0')) {
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_BAD_REQUEST);
	} else if (!rr_server_authorize(srv, req->principal, m.topic[0] != '\0' ? m.topic : "*",
	                                (uint8_t) info.action)) {
		RR_LOG_WARN("a client was denied an extension command: no ACL rule gives it the right");
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_DENIED);
	} else if (!rr_consensus_is_leader(srv->cluster.consensus)) {
		rr_srvcl_redirect_group(&srv->cluster, m.request_id, req->reply);
	} else if (m.topic[0] != '\0' && !rr_srvtopic_table_ready(srv)) {
		rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_BUSY);
	} else if (m.topic[0] != '\0') {
		bool exists = false;
		bool enabled = topic_has_ext(srv, m.topic, m.ext, &exists);

		if (!exists) {
			rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_UNKNOWN_TOPIC);
		} else if (!enabled) {
			rr_srvcl_set_error(req->reply, m.request_id, RR_NET_ERR_EXT_UNKNOWN_OP);
		} else {
			req->ext_run = true;
		}
	} else {
		req->ext_run = true;
	}

	rr_srvcl_complete(srv, req);
}

static int propose_code(rr_status_t st)
{
	switch (st) {
		case RR_OK:
			return 0;
		case RR_ERR_DENIED:
			return RR_EXT_PROPOSE_NOT_LEADER;
		case RR_ERR_EXT_MISSING:
		case RR_ERR_NOT_FOUND:
			return RR_EXT_PROPOSE_NOT_ENABLED;
		case RR_ERR_CONFLICT:
			return RR_EXT_PROPOSE_CONFLICT;
		case RR_ERR_LIMIT:
			return RR_EXT_PROPOSE_TOO_BIG;
		case RR_ERR_TIMEOUT:
		case RR_ERR_NOMEM:
			return RR_EXT_PROPOSE_BUSY;
		default:
			return RR_EXT_PROPOSE_INVALID;
	}
}

/*
 * Raft thread. Propose the blob and wait in cl_pending, like a topic change. Any answer here other
 * than a proposal that waits completes the request.
 */
void rr_srvextcmd_propose(struct rr_server *srv, client_req_t *req)
{
	rr_srvext_propose_t *p = req->propose;
	uint64_t now = 0;

	if (rr_srvcl_pending_busy(srv, req)) {
		return;
	}

	rr_status_t st = rr_server_topic_ext_blob(srv, p->ext, p->topic, p->expected_version, p->blob,
	                                          p->len, &req->index, &req->topic_id);

	if (st == RR_OK && rr_srvclock_us(&now) != RR_OK) {
		st = RR_ERR_IO;
	}

	if (st != RR_OK) {
		p->status = propose_code(st);
		rr_srvcl_complete(srv, req);
		return;
	}

	req->deadline_us = now + CLIENT_PENDING_US;
	srv->cl_pending = req;
}

/* Raft thread. The entry is applied: the call succeeded when the version of the topic moved. */
void rr_srvextcmd_propose_answer(struct rr_server *srv, client_req_t *req)
{
	rr_srvext_propose_t *p = req->propose;
	rr_topic_def_t def;

	if (rr_apply_topic_def(srv->cluster.replay.apply, req->topic_id, &def) != RR_OK) {
		p->status = RR_EXT_PROPOSE_NOT_ENABLED;
	} else if (def.ext_version > p->expected_version) {
		p->new_version = def.ext_version;
		p->status = 0;
	} else {
		p->status = RR_EXT_PROPOSE_CONFLICT;
	}
}

/*
 * Raft thread. Read the blob of the topic for this extension and its extension version. A blob
 * that has no file yet reads as empty.
 */
void rr_srvextcmd_blob(struct rr_server *srv, client_req_t *req)
{
	rr_srvext_propose_t *p = req->propose;
	rr_apply_t *a = srv->cluster.replay.apply;
	rr_topic_def_t def;
	uint32_t id = 0;

	p->status = RR_EXT_PROPOSE_NOT_ENABLED;

	if (!rr_consensus_is_leader(srv->cluster.consensus)) {
		p->status = RR_EXT_PROPOSE_NOT_LEADER;
	} else if (rr_apply_find_topic_name(a, p->topic, &id) == RR_OK &&
	           rr_apply_topic_def(a, id, &def) == RR_OK) {
		for (uint32_t i = 0; i < def.ext_count; i++) {
			if (strcmp(def.exts[i].name, p->ext) != 0) {
				continue;
			}

			const uint8_t *kek = NULL;
			rr_status_t st = rr_server_topic_kek(srv, def.encrypted, &kek);

			if (st == RR_OK) {
				st = rr_extblob_read(srv->cluster.files_dir, id, p->ext, kek, &p->out, &p->out_len);
			}

			if (st == RR_ERR_NOT_FOUND) {
				st = RR_OK;
			}

			p->new_version = def.ext_version;
			p->status = st == RR_OK ? 0 : RR_EXT_PROPOSE_INVALID;
			break;
		}
	}

	rr_srvcl_complete(srv, req);
}

/* Client thread, inside a handler: read a blob through the Raft thread. */
static int client_blob(void *ctx, const char *ext, const char *topic, uint8_t **blob, size_t *len,
                       uint32_t *version)
{
	rr_srvext_propose_t p = {.ext = ext, .topic = topic, .status = RR_EXT_PROPOSE_BUSY};
	rr_net_client_reply_t *reply = rr_alloc(RR_MEM_EXT, sizeof(*reply));
	client_req_t req = {0};

	if (reply == NULL) {
		return RR_EXT_PROPOSE_BUSY;
	}

	memset(reply, 0, sizeof(*reply));
	req.type = RR_SRVCL_EXT_BLOB;
	req.reply = reply;
	req.propose = &p;
	rr_srvcl_submit(ctx, &req, 0);
	rr_free(reply);

	if (p.status == 0) {
		*blob = p.out;
		*len = p.out_len;
		*version = p.new_version;
	} else {
		rr_free(p.out);
	}

	return p.status;
}

/* Client thread, inside a handler: hand the call to the Raft thread and wait for it. */
static int client_propose(void *ctx, const char *ext, const char *topic, uint32_t expected_version,
                          const uint8_t *blob, size_t len, uint32_t *new_version)
{
	rr_srvext_propose_t p = {.ext = ext,
	                         .topic = topic,
	                         .expected_version = expected_version,
	                         .blob = blob,
	                         .len = len,
	                         .status = RR_EXT_PROPOSE_BUSY};
	rr_net_client_reply_t *reply = rr_alloc(RR_MEM_EXT, sizeof(*reply));
	client_req_t req = {0};

	if (reply == NULL) {
		return RR_EXT_PROPOSE_BUSY;
	}

	memset(reply, 0, sizeof(*reply));
	req.type = RR_SRVCL_EXT_PROPOSE;
	req.reply = reply;
	req.propose = &p;
	rr_srvcl_submit(ctx, &req, 0);
	rr_free(reply);

	if (p.status == 0) {
		*new_version = p.new_version;
	}

	return p.status;
}

/* Client thread, after the Raft thread passed the request. Fills the reply. */
void rr_srvextcmd_run(struct rr_server *srv, client_req_t *req)
{
	rr_net_ext_command_t m;
	rr_ext_command_result_t res;
	rr_net_client_reply_t *reply = req->reply;
	size_t room = RR_NET_EXT_COMMAND_OK_FIXED + RR_NET_EXT_COMMAND_BODY_MAX;
	uint8_t *buf = rr_alloc(RR_MEM_EXT, room);

	if (rr_net_ext_command_decode(req->body, req->len, &m) != RR_OK) {
		rr_srvcl_set_error(reply, rr_srvcl_request_id(req->body, req->len), RR_NET_ERR_BAD_REQUEST);
		rr_free(buf);
		return;
	}

	if (buf == NULL) {
		rr_srvcl_set_error(reply, m.request_id, RR_NET_ERR_BUSY);
		return;
	}

	rr_hooks_call_t call = {.propose = client_propose, .blob_get = client_blob, .ctx = srv};
	rr_status_t st = rr_hooks_command_run(m.ext, m.op, m.topic, req->principal, m.body, m.body_len,
	                                      buf + RR_NET_EXT_COMMAND_OK_FIXED,
	                                      RR_NET_EXT_COMMAND_BODY_MAX, &call, &res);

	if (st == RR_ERR_NOT_FOUND) {
		rr_srvcl_set_error(reply, m.request_id, RR_NET_ERR_EXT_UNKNOWN_OP);
	} else if (st != RR_OK) {
		RR_LOG_WARN("an extension command failed (extension = %s, op = %s)", m.ext, m.op);
		rr_srvcl_set_error(reply, m.request_id, RR_NET_ERR_INTERNAL);
	} else if (res.code == 0) {
		rr_net_ext_command_ok_head_encode(m.request_id, 0, 0, res.reply_len, buf);
		reply->type = RR_NET_FRAME_EXT_COMMAND_OK;
		reply->len = RR_NET_EXT_COMMAND_OK_FIXED + res.reply_len;
		reply->big = buf;
		return;
	} else {
		rr_net_ext_command_ok_t ok = {.request_id = m.request_id, .code = (uint32_t) res.code};
		size_t len = 0;

		memcpy(ok.text, res.text, sizeof(ok.text));

		if (rr_net_ext_command_ok_encode(&ok, reply->body, sizeof(reply->body), &len) == RR_OK) {
			reply->type = RR_NET_FRAME_EXT_COMMAND_OK;
			reply->len = len;
		} else {
			rr_srvcl_set_error(reply, m.request_id, RR_NET_ERR_INTERNAL);
		}
	}

	rr_free(buf);
}
