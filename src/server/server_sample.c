/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/acl.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/storage/topic_reader.h"
#include "ratchet/txn/apply.h"
#include "server_client_internal.h"

/* A file that retention deletes while the reader opens it: look again this many times. */
#define SAMPLE_TRIES 3

static void fail(client_req_t *req, uint32_t rid, uint16_t code)
{
	rr_srvcl_set_error(req->reply, rid, code);
}

/* Raft thread. The right is checked before the topic is looked up, as for a subscription. */
void rr_srvsample_check(struct rr_server *srv, client_req_t *req)
{
	rr_net_sample_t m;
	rr_server_group_t *grp = NULL;
	rr_topic_def_t def;
	uint32_t topic_id = 0;
	uint32_t elsewhere = 0;

	if (rr_net_sample_decode(req->body, req->len, &m) != RR_OK) {
		fail(req, rr_srvcl_request_id(req->body, req->len), RR_NET_ERR_BAD_REQUEST);
		rr_srvcl_complete(srv, req);
		return;
	}

	uint16_t code = rr_srvcl_topic_route(srv, req->principal, m.name, RR_ACL_CONSUME, &topic_id,
	                                     &grp, &elsewhere);
	rr_apply_t *a = grp != NULL ? grp->replay.apply : NULL;

	if (elsewhere != 0) {
		rr_srvcl_redirect_member(srv, elsewhere, m.request_id, req->reply);
	} else if (code != 0) {
		if (code == RR_NET_ERR_DENIED) {
			RR_LOG_WARN("a client was denied a sample: no ACL rule gives it consume on the topic");
		}

		fail(req, m.request_id, code);
	} else if (rr_srvcl_consumer_redirect(grp, m.request_id, req->reply)) {
		RR_LOG_DEBUG("a sample on the leader was redirected to another node");
	} else if (topic_id == 0 && rr_srvtwait_unknown(srv, req, m.request_id)) {
		return;
	} else if (topic_id == 0 || rr_server_topic_dropping(grp, topic_id)) {
		fail(req, m.request_id, RR_NET_ERR_UNKNOWN_TOPIC);
	} else {
		const _Atomic uint64_t *visible = rr_apply_topic_visible(a, topic_id);
		const _Atomic uint64_t *first = rr_apply_topic_first(a, topic_id);
		rr_srvsample_t *s = &req->sample;
		const rr_global_config_t *g = &srv->cfg.global;

		if (visible == NULL || first == NULL || rr_apply_topic_def(a, topic_id, &def) != RR_OK ||
		    def.partition_count > RR_TOPIC_PARTITIONS_MAX || (def.encrypted && !srv->has_kek) ||
		    rr_server_topic_dir(grp, m.name, s->dir, sizeof(s->dir)) != RR_OK) {
			fail(req, m.request_id, RR_NET_ERR_INTERNAL);
		} else {
			uint32_t budget = m.budget == 0 ? g->batch_bytes : m.budget;

			s->request_id = m.request_id;
			s->budget = budget > g->batch_max_bytes ? g->batch_max_bytes : budget;
			s->partitions = def.partition_count;
			s->topic_id = topic_id;
			s->ext_mask = rr_apply_ext_mask(&def);
			s->group_id = grp != NULL ? grp->id : 0u;
			s->role = (uint8_t) rr_srvext_role(grp);
			s->encrypted = def.encrypted;
			s->first = atomic_load_explicit(first, memory_order_acquire);
			s->visible = atomic_load_explicit(visible, memory_order_acquire);
			memcpy(s->topic, m.name, strlen(m.name) + 1u);
			req->sample_run = true;
			RR_LOG_INFO("a client sampled a topic (principal = %s, topic = %s)", req->principal,
			            m.name);
		}
	}

	rr_srvcl_complete(srv, req);
}

/* The reply for a message that the reader holds. Its pointers are valid until the reader closes. */
static rr_status_t encode_message(const rr_srvsample_t *s, const rr_topic_msg_t *msg,
                                  rr_net_client_reply_t *reply)
{
	rr_net_sample_ok_t ok;
	size_t rec_size = 0;
	size_t len = 0;
	uint64_t held = (uint64_t) msg->key_len + msg->hdr_block_len;

	memset(&ok, 0, sizeof(ok));
	ok.request_id = s->request_id;
	ok.count = 1;
	ok.sequence = msg->topic_seq;
	ok.commit_time_us = msg->commit_ts_us;
	ok.value_size = msg->value_len;
	ok.rec.payload_tag = msg->payload_tag;
	memcpy(ok.rec.idem_key, msg->idem_key, RR_IDEM_KEY_BYTES);
	ok.rec.hdr_block = msg->hdr_block;
	ok.rec.hdr_block_len = msg->hdr_block_len;
	ok.rec.key = msg->key;
	ok.rec.key_len = msg->key_len;

	if (held > s->budget) {
		return RR_ERR_LIMIT;
	}

	if (held + msg->value_len > s->budget) {
		ok.flags = RR_NET_SAMPLE_VALUE_OMITTED;
	} else {
		ok.rec.value = msg->value;
		ok.rec.value_len = msg->value_len;
	}

	rr_status_t st = rr_record_size(&ok.rec, &rec_size);

	if (st != RR_OK) {
		return st;
	}

	size_t cap = RR_NET_SAMPLE_OK_FIXED + RR_NET_SAMPLE_ENTRY_FIXED + rec_size;
	uint8_t *buf = rr_alloc(RR_MEM_NET, cap);

	if (buf == NULL) {
		return RR_ERR_NOMEM;
	}

	st = rr_net_sample_ok_encode(&ok, buf, cap, &len);

	if (st != RR_OK) {
		rr_free(buf);
		return st;
	}

	reply->type = RR_NET_FRAME_SAMPLE_OK;
	reply->len = len;
	reply->big = buf;
	return RR_OK;
}

/* One try: the first message left in the topic. RR_ERR_NOT_FOUND asks for another try. */
static rr_status_t read_one(const struct rr_server *srv, const rr_srvsample_t *s,
                            rr_net_client_reply_t *reply, bool *got, rr_ext_sample_event_t *ev)
{
	rr_topic_reader_t *r = NULL;
	rr_topic_msg_t msg;
	const uint8_t *kek = s->encrypted ? srv->kek : NULL;
	rr_status_t st = rr_topic_reader_open(s->dir, s->partitions, kek, s->first, &r);

	if (st != RR_OK) {
		return st;
	}

	st = rr_topic_reader_peek(r, s->visible, &msg, got);

	if (st == RR_OK && *got) {
		ev->sequence = msg.topic_seq;
		ev->value_size = msg.value_len;
		st = encode_message(s, &msg, reply);
	}

	rr_topic_reader_close(r);
	return st;
}

static void reply_none(client_req_t *req)
{
	rr_net_sample_ok_t none;
	size_t len = 0;

	memset(&none, 0, sizeof(none));
	none.request_id = req->sample.request_id;

	if (rr_net_sample_ok_encode(&none, req->reply->body, sizeof(req->reply->body), &len) == RR_OK) {
		req->reply->type = RR_NET_FRAME_SAMPLE_OK;
		req->reply->len = len;
	} else {
		fail(req, req->sample.request_id, RR_NET_ERR_INTERNAL);
	}
}

static void reply_failure(client_req_t *req, rr_status_t st)
{
	uint32_t rid = req->sample.request_id;

	switch (st) {
		case RR_ERR_LIMIT:
			fail(req, rid, RR_NET_ERR_LIMIT);
			break;
		case RR_ERR_NOT_FOUND:
		case RR_ERR_NOMEM:
			fail(req, rid, RR_NET_ERR_BUSY);
			break;
		default:
			RR_LOG_ERROR("cannot read a sample, status %d (topic = %s)", (int) st,
			             req->sample.topic);
			fail(req, rid, RR_NET_ERR_INTERNAL);
			break;
	}
}

/* Client thread. It reads files only: it touches no table that the Raft thread owns. */
void rr_srvsample_run(struct rr_server *srv, client_req_t *req)
{
	const rr_srvsample_t *s = &req->sample;
	rr_ext_sample_event_t ev = {.size = (uint32_t) sizeof(ev),
	                            .topic_id = s->topic_id,
	                            .principal = req->principal,
	                            .start_us = rr_hooks_now_us(),
	                            .group_id = s->group_id,
	                            .group_role = s->role};
	rr_status_t st = RR_OK;
	bool got = false;

	if (s->first < s->visible) {
		st = RR_ERR_NOT_FOUND;

		for (int i = 0; i < SAMPLE_TRIES && st == RR_ERR_NOT_FOUND; i++) {
			st = read_one(srv, s, req->reply, &got, &ev);
		}
	}

	if (st != RR_OK) {
		reply_failure(req, st);
	} else if (!got) {
		reply_none(req);
	}

	rr_hooks_after_sample(&ev, (int) st, s->ext_mask);
}
