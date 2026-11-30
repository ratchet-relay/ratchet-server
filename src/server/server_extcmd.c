#include <string.h>

#include "abi/hooks.h"
#include "core/log.h"
#include "core/mem.h"
#include "format/acl.h"
#include "format/ext_payload.h"
#include "server_client_internal.h"

_Static_assert(RR_EXT_ACTION_CONSUME == RR_ACL_CONSUME, "the API action is the ACL action");
_Static_assert(RR_EXT_ACTION_ADMIN == RR_ACL_ADMIN, "the API action is the ACL action");
_Static_assert(RR_NET_CLIENT_REPLY_MAX >= RR_NET_EXT_COMMAND_OK_FIXED + RR_NET_EXT_TEXT_BYTES,
               "an error reply fits the reply array");

static bool topic_has_ext(struct rr_server *srv, const char *topic, const char *ext, bool *exists)
{
	rr_apply_t *a = srv->replay.apply;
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
	} else if (!rr_consensus_is_leader(srv->consensus)) {
		rr_srvcl_reply_status(srv, RR_ERR_DENIED, m.request_id, req->reply);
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

/* Client thread, after the Raft thread passed the request. Fills the reply. */
void rr_srvextcmd_run(client_req_t *req)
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

	rr_status_t st =
	    rr_hooks_command_call(m.ext, m.op, m.topic, req->principal, m.body, m.body_len,
	                          buf + RR_NET_EXT_COMMAND_OK_FIXED, RR_NET_EXT_COMMAND_BODY_MAX, &res);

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
