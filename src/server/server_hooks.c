/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "server_client_internal.h"
#include "server_clock_internal.h"

/* The scope mask of a topic for a hook of one topic. A lookup costs a copy of the definition. */
static uint32_t topic_mask(struct rr_server *srv, uint32_t topic_id, const char *name)
{
	rr_topic_def_t def;
	uint32_t id = topic_id;

	if (!rr_hooks_has_scoped()) {
		return RR_EXT_MASK_ALL;
	}

	const rr_server_group_t *g =
	    id != 0 ? rr_srvtopic_group(srv, id) : rr_srvtopic_group_named(srv, name, &id);

	return g != NULL && rr_apply_topic_def(g->replay.apply, id, &def) == RR_OK
	           ? rr_apply_ext_mask(&def)
			   : RR_EXT_MASK_ALL;
}

uint16_t rr_srvhook_publish_before(struct rr_server *srv, const rr_server_group_t *g,
                                   const client_req_t *req, const rr_net_publish_msg_t *m,
                                   bool in_txn, rr_ext_publish_event_t *ev)
{
	memset(ev, 0, sizeof(*ev));

	if (!rr_hooks_active()) {
		return 0;
	}

	ev->in_txn = in_txn ? 1u : 0u;
	ev->key_bytes = m->rec.key_len;
	ev->value_bytes = m->rec.value_len;
	ev->session_id = req->session_id;
	ev->principal_hash = rr_hooks_principal_hash(req->principal);
	ev->principal = req->principal;
	ev->topic = m->topic;
	ev->group_id = g != NULL ? g->id : 0u;
	ev->group_role = rr_srvext_role(g);

	return rr_hooks_before_publish(ev, topic_mask(srv, 0, m->topic)) == RR_EXT_REJECT
	           ? (uint16_t) RR_NET_ERR_DENIED
			   : 0u;
}

void rr_srvhook_publish_after(struct rr_server *srv, rr_ext_publish_event_t *ev, uint32_t topic_id,
                              int result)
{
	if (ev->size == 0) {
		return;
	}

	ev->topic_id = topic_id;
	rr_hooks_after_publish(ev, result, topic_mask(srv, topic_id, ev->topic));
}

/* Raft thread only. A flood of rejects logs one line per second. */
#define REJECT_WARN_US 1000000ull

static uint64_t g_reject_count;
static uint64_t g_reject_warn_us;

static void warn_reject(const rr_ext_verdict_t *v)
{
	uint64_t now = 0;

	g_reject_count++;

	if (rr_srvclock_us(&now) != RR_OK || now - g_reject_warn_us < REJECT_WARN_US) {
		return;
	}

	RR_LOG_WARN("extension %s rejected %llu publishes, last code %u: %s", v->ext,
	            (unsigned long long) g_reject_count, (unsigned) v->code, v->text);
	g_reject_count = 0;
	g_reject_warn_us = now;
}

bool rr_srvhook_validate(struct rr_server *srv, const rr_server_group_t *g, const client_req_t *req,
                         const rr_net_publish_msg_t *m, bool in_txn, uint32_t topic_id,
                         rr_ext_verdict_t *verdict, uint32_t *tag)
{
	rr_ext_validate_event_t ev;

	memset(verdict, 0, sizeof(*verdict));
	*tag = 0;

	if (!rr_hooks_active()) {
		return false;
	}

	memset(&ev, 0, sizeof(ev));
	ev.size = (uint32_t) sizeof(ev);
	ev.in_txn = in_txn ? 1u : 0u;
	ev.topic_id = topic_id;
	ev.key_bytes = m->rec.key_len;
	ev.value_bytes = m->rec.value_len;
	ev.key = m->rec.key_len != 0 ? m->rec.key : NULL;
	ev.value = m->rec.value_len != 0 ? m->rec.value : NULL;
	ev.session_id = req->session_id;
	ev.principal_hash = rr_hooks_principal_hash(req->principal);
	ev.principal = req->principal;
	ev.topic = m->topic;
	ev.group_id = g != NULL ? g->id : 0u;
	ev.group_role = rr_srvext_role(g);

	if (rr_hooks_validate_publish(&ev, topic_mask(srv, topic_id, m->topic), verdict) ==
	    RR_EXT_REJECT) {
		warn_reject(verdict);
		return true;
	}

	*tag = verdict->payload_tag;
	return false;
}

void rr_srvhook_reject_reply(client_req_t *req, uint32_t request_id, const rr_ext_verdict_t *v)
{
	rr_net_ext_rejected_t m = {.request_id = request_id, .code = v->code};
	size_t len = 0;

	snprintf(m.ext, sizeof(m.ext), "%s", v->ext);
	snprintf(m.text, sizeof(m.text), "%s", v->text);

	if (rr_net_ext_rejected_encode(&m, req->reply->body, &len) != RR_OK) {
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_INTERNAL);
		return;
	}

	req->reply->type = RR_NET_FRAME_EXT_REJECTED;
	req->reply->len = len;
}

uint16_t rr_srvhook_commit_before(const rr_server_group_t *g, client_req_t *req, uint32_t kind,
                                  uint32_t messages, size_t bytes)
{
	rr_ext_commit_event_t ev;

	if (!rr_hooks_active()) {
		return 0;
	}

	memset(&ev, 0, sizeof(ev));
	ev.kind = kind;
	ev.messages = messages;
	ev.bytes = (uint32_t) bytes;
	ev.session_id = req->session_id;
	ev.principal_hash = rr_hooks_principal_hash(req->principal);
	ev.principal = req->principal;
	ev.group_id = g != NULL ? g->id : 0u;
	ev.group_role = rr_srvext_role(g);

	int verdict = rr_hooks_before_commit(&ev);

	req->hook_kind = kind;
	req->hook_messages = messages;
	req->hook_bytes = ev.bytes;
	req->hook_group_id = ev.group_id;
	req->hook_role = ev.group_role;
	req->hook_start_us = ev.start_us;

	return verdict == RR_EXT_REJECT ? (uint16_t) RR_NET_ERR_DENIED : 0u;
}

void rr_srvhook_commit_after(client_req_t *req, int result)
{
	rr_ext_commit_event_t ev;

	if (req->hook_kind == 0) {
		return;
	}

	memset(&ev, 0, sizeof(ev));
	ev.size = (uint32_t) sizeof(ev);
	ev.kind = req->hook_kind;
	ev.messages = req->hook_messages;
	ev.bytes = req->hook_bytes;
	ev.session_id = req->session_id;
	ev.principal_hash = rr_hooks_principal_hash(req->principal);
	ev.principal = req->principal;
	ev.start_us = req->hook_start_us;
	ev.log_index = req->index;
	ev.group_id = req->hook_group_id;
	ev.group_role = req->hook_role;
	req->hook_kind = 0;
	rr_hooks_after_commit(&ev, result);
}
