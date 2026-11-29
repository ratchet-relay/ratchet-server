#include <string.h>

#include "abi/hooks.h"
#include "server_client_internal.h"

/* The scope mask of a topic for a hook of one topic. A lookup costs a copy of the definition. */
static uint32_t topic_mask(struct rr_server *srv, uint32_t topic_id, const char *name)
{
	rr_topic_def_t def;
	uint32_t id = topic_id;

	if (!rr_hooks_has_scoped()) {
		return RR_EXT_MASK_ALL;
	}

	if (id == 0 && rr_apply_find_topic_name(srv->replay.apply, name, &id) != RR_OK) {
		return RR_EXT_MASK_ALL;
	}

	return rr_apply_topic_def(srv->replay.apply, id, &def) == RR_OK ? rr_apply_ext_mask(&def)
	                                                                 : RR_EXT_MASK_ALL;
}

uint16_t rr_srvhook_publish_before(struct rr_server *srv, const client_req_t *req,
                                   const rr_net_publish_msg_t *m,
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

	return rr_hooks_before_publish(ev, topic_mask(srv, 0, m->topic)) == RR_EXT_REJECT ? (uint16_t) RR_NET_ERR_DENIED : 0u;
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

uint16_t rr_srvhook_commit_before(client_req_t *req, uint32_t kind, uint32_t messages, size_t bytes)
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

	int verdict = rr_hooks_before_commit(&ev);

	req->hook_kind = kind;
	req->hook_messages = messages;
	req->hook_bytes = ev.bytes;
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
	req->hook_kind = 0;
	rr_hooks_after_commit(&ev, result);
}
