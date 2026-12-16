/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/limits.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/hdrblock.h"
#include "ratchet/server/server.h"
#include "server_client_internal.h"
#include "server_clock_internal.h"
#include "server_txn_internal.h"

/* A flood of refused publishes with no reply logs one line per this many microseconds. */
#define NONE_WARN_US 1000000ull

typedef struct txn_session {
	struct txn_session *next;
	uint64_t session_id;
	rr_server_group_t *group; /* the group that BEGIN chose. NULL once it is closed */
	bool aborted;             /* the transaction is gone: the next request on it says so */
	uint8_t role;             /* RR_EXT_ROLE_* at BEGIN: an abort after a lost lead reports it */
	uint32_t group_id;
	uint64_t deadline_us;
	uint8_t *buf; /* the staged messages: topic id (4) and one record each */
	size_t len;
	size_t cap;
	uint32_t count;
	txn_ids_t ids;
	uint64_t begin_us;       /* set only while an extension has hooks */
	uint64_t principal_hash; /* the same */
} txn_session_t;

static size_t bucket_of(uint64_t session_id)
{
	return (size_t) ((session_id ^ (session_id >> 32)) % RR_SERVER_TXN_BUCKETS);
}

static txn_session_t *find(const struct rr_server *srv, uint64_t session_id)
{
	for (txn_session_t *s = srv->txn_sessions[bucket_of(session_id)]; s != NULL; s = s->next) {
		if (s->session_id == session_id) {
			return s;
		}
	}

	return NULL;
}

/* Free the staged messages. The session stays, marked aborted. */
static void abort_session(struct rr_server *srv, txn_session_t *s)
{
	srv->txn_staged_bytes -= s->len;
	rr_free(s->buf);
	txn_ids_free(&s->ids);
	s->buf = NULL;
	s->len = 0;
	s->cap = 0;
	s->count = 0;
	s->aborted = true;
}

static void drop_session(struct rr_server *srv, txn_session_t *s)
{
	txn_session_t **link = &srv->txn_sessions[bucket_of(s->session_id)];

	abort_session(srv, s);

	while (*link != s) {
		link = &(*link)->next;
	}

	*link = s->next;
	rr_free(s);
}

/* An open transaction ends with no commit. Call it before the staged messages are freed. */
static void hook_txn_abort(const txn_session_t *s, uint32_t reason)
{
	rr_ext_txn_event_t ev;

	if (!rr_hooks_active() || s->aborted) {
		return;
	}

	memset(&ev, 0, sizeof(ev));
	ev.reason = reason;
	ev.messages = s->count;
	ev.bytes = (uint32_t) s->len;
	ev.session_id = s->session_id;
	ev.principal_hash = s->principal_hash;
	ev.start_us = s->begin_us;
	ev.group_id = s->group_id;
	ev.group_role = s->role;
	rr_hooks_on_txn_abort(&ev);
}

/* A propose that was refused before it reached the log: the same request may be sent again. */
static bool retryable(rr_status_t st)
{
	return st == RR_ERR_NOMEM || st == RR_ERR_TIMEOUT;
}

static void reply_error(struct rr_server *srv, client_req_t *req, uint32_t rid, uint16_t code)
{
	rr_srvcl_set_error(req->reply, rid, code);
	rr_srvcl_complete(srv, req);
}

void rr_srvtxn_reply_error(struct rr_server *srv, client_req_t *req, uint32_t request_id,
                           uint16_t code)
{
	reply_error(srv, req, request_id, code);
}

static uint64_t now_us(void)
{
	uint64_t now = 0;

	return rr_srvclock_us(&now) == RR_OK ? now : 0;
}

/* A publish with ack mode NONE that is refused has no reply: count it, log it at a low rate. */
static void none_reject(struct rr_server *srv, uint16_t code)
{
	uint64_t now = now_us();

	srv->none_rejects++;

	if (now - srv->none_warn_us >= NONE_WARN_US) {
		RR_LOG_WARN("refused %llu publishes that have no reply, last error code %u",
		            (unsigned long long) srv->none_rejects, (unsigned) code);
		srv->none_rejects = 0;
		srv->none_warn_us = now;
	}
}

/* Whether the headers of a record break a rule for clients. */
static bool headers_refused(const rr_record_t *r)
{
	size_t count = 0;
	rr_status_t st = rr_hdrblock_client_check(r->hdr_block, r->hdr_block_len, &count);

	if (st == RR_ERR_LIMIT) {
		RR_LOG_DEBUG("refused a publish: %zu headers, a client may send %u", count,
		             (unsigned) RR_HDR_CLIENT_COUNT_MAX);
	} else if (st == RR_ERR_DENIED) {
		RR_LOG_DEBUG("refused a publish: a header name starts with " RR_HDR_BROKER_PREFIX
		             ", which is kept for the broker");
	} else if (st == RR_ERR_EXISTS) {
		RR_LOG_DEBUG("refused a publish: a header name repeats an earlier one, compared without "
		             "case");
	}

	return st != RR_OK;
}

/*
 * The error code for a refused message, or 0 when it passes. g and topic_id are from
 * rr_srvcl_topic_access: check the right first, so a client cannot find out which topics exist.
 */
static uint16_t check_message(rr_server_group_t *g, const rr_net_publish_msg_t *m,
                              uint32_t topic_id)
{
	const rr_record_t *r = &m->rec;
	uint32_t max = 0;
	static const uint8_t zero[RR_IDEM_KEY_BYTES] = {0};

	if (topic_id == 0 || rr_server_topic_dropping(g, topic_id)) {
		return RR_NET_ERR_UNKNOWN_TOPIC;
	}

	if (rr_apply_topic_closed(g->replay.apply, topic_id)) {
		return RR_NET_ERR_EXT_FAILED;
	}

	if (r->offset_delta != 0 || r->seq_delta != 0 || r->ts_delta_us != 0 || r->payload_tag != 0 ||
	    memcmp(r->idem_key, zero, RR_IDEM_KEY_BYTES) == 0) {
		return RR_NET_ERR_BAD_REQUEST;
	}

	if (headers_refused(r)) {
		return RR_NET_ERR_BAD_REQUEST;
	}

	if (rr_apply_topic_max_message(g->replay.apply, topic_id, &max) != RR_OK) {
		return RR_NET_ERR_INTERNAL;
	}

	if ((uint64_t) r->key_len + r->value_len > max) {
		return RR_NET_ERR_MESSAGE_TOO_LARGE;
	}

	return 0;
}

/* Add topic id and record to the staged bytes. */
static rr_status_t append_staged(txn_session_t *s, uint32_t topic_id, const uint8_t *rec,
                                 size_t len, uint32_t tag)
{
	size_t need = s->len + RR_TXN_MSG_PREFIX_BYTES + len;

	if (need > s->cap) {
		size_t cap = s->cap == 0 ? 4096u : s->cap * 2u;

		while (cap < need) {
			cap *= 2u;
		}

		uint8_t *p = rr_realloc(RR_MEM_TXN, s->buf, cap);

		if (p == NULL) {
			return RR_ERR_NOMEM;
		}

		s->buf = p;
		s->cap = cap;
	}

	rr_put_le32(s->buf + s->len, topic_id);
	memcpy(s->buf + s->len + RR_TXN_MSG_PREFIX_BYTES, rec, len);

	if (tag != 0) {
		rr_put_le32(s->buf + s->len + RR_TXN_MSG_PREFIX_BYTES + RR_RECORD_TAG_OFFSET, tag);
	}

	s->len = need;
	return RR_OK;
}

static void handle_begin(struct rr_server *srv, client_req_t *req)
{
	rr_server_group_t *g = NULL;
	rr_net_begin_t m;
	uint32_t topic_id = 0;

	if (rr_net_begin_decode(req->body, req->len, &m) != RR_OK) {
		reply_error(srv, req, rr_srvcl_request_id(req->body, req->len), RR_NET_ERR_BAD_REQUEST);
		return;
	}

	uint32_t rid = m.request_id;
	uint32_t elsewhere = 0;
	uint16_t code = rr_srvcl_topic_route(srv, req->principal, m.topic, RR_ACL_PUBLISH, &topic_id,
	                                     &g, &elsewhere);

	if (elsewhere != 0) {
		rr_srvcl_redirect_elsewhere(srv, elsewhere, rid, req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (g == NULL) {
		reply_error(srv, req, rid, code);
		return;
	}

	if (!rr_consensus_is_leader(g->consensus)) {
		rr_srvcl_redirect_group(g, rid, req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (code == 0 && topic_id == 0 && rr_srvtwait_unknown(srv, req, rid)) {
		return;
	}

	if (code == 0 && topic_id == 0) {
		code = RR_NET_ERR_UNKNOWN_TOPIC;
	}

	if (code != 0) {
		reply_error(srv, req, rid, code);
		return;
	}

	txn_session_t *s = find(srv, req->session_id);

	if (s != NULL && !s->aborted) {
		reply_error(srv, req, rid, RR_NET_ERR_BAD_REQUEST);
		return;
	}

	if (s == NULL) {
		s = RR_NEW(RR_MEM_TXN, txn_session_t);

		if (s == NULL) {
			reply_error(srv, req, rid, RR_NET_ERR_BUSY);
			return;
		}

		s->session_id = req->session_id;
		s->next = srv->txn_sessions[bucket_of(s->session_id)];
		srv->txn_sessions[bucket_of(s->session_id)] = s;
	}

	s->group = g;
	s->aborted = false;
	s->deadline_us = now_us() + (uint64_t) srv->cfg.global.txn_timeout_ms * 1000ull;

	if (rr_hooks_active()) {
		rr_ext_txn_event_t ev;

		memset(&ev, 0, sizeof(ev));
		ev.session_id = req->session_id;
		ev.principal_hash = rr_hooks_principal_hash(req->principal);
		ev.group_id = g->id;
		ev.group_role = rr_srvext_role(g);
		rr_hooks_on_txn_begin(&ev);
		s->begin_us = ev.start_us;
		s->group_id = ev.group_id;
		s->role = (uint8_t) ev.group_role;
		s->principal_hash = ev.principal_hash;
	}

	rr_net_begin_ok_t ok = {rid, srv->cfg.global.txn_timeout_ms};

	rr_net_begin_ok_encode(&ok, req->reply->body);
	req->reply->type = RR_NET_FRAME_BEGIN_OK;
	req->reply->len = RR_NET_BEGIN_OK_BYTES;
	rr_srvcl_complete(srv, req);
}

/* The commit waits for its entry: the tick answers it. */
static void wait_for_apply(rr_server_group_t *g, client_req_t *req, uint32_t rid, uint64_t index)
{
	req->group = g;
	req->request_id = rid;
	req->index = index;
	req->lost = false;
	req->wait_next = NULL;
	req->wait_kind = RR_SRVCL_WAIT_COMMIT;

	if (g->cl_wait_tail != NULL) {
		g->cl_wait_tail->wait_next = req;
	} else {
		g->cl_wait_head = req;
	}

	g->cl_wait_tail = req;
}

void rr_srvtxn_wait(rr_server_group_t *g, client_req_t *req, uint32_t request_id, uint64_t index)
{
	wait_for_apply(g, req, request_id, index);
}

static bool zero_id(const uint8_t *id)
{
	for (size_t i = 0; i < RR_NET_TXN_ID_BYTES; i++) {
		if (id[i] != 0) {
			return false;
		}
	}

	return true;
}

static void handle_commit(struct rr_server *srv, client_req_t *req)
{
	rr_net_txn_ref_t ref;

	if (rr_net_txn_ref_decode(req->body, req->len, &ref) != RR_OK) {
		reply_error(srv, req, rr_srvcl_request_id(req->body, req->len), RR_NET_ERR_BAD_REQUEST);
		return;
	}

	if (!zero_id(ref.id)) {
		rr_srvdecide_handle(srv, req, true, ref.id, ref.request_id);
		return;
	}

	txn_session_t *s = find(srv, req->session_id);

	if (s == NULL) {
		reply_error(srv, req, ref.request_id, RR_NET_ERR_TXN_UNKNOWN);
		return;
	}

	if (s->aborted) {
		drop_session(srv, s);
		reply_error(srv, req, ref.request_id, RR_NET_ERR_TXN_ABORTED);
		return;
	}

	if (s->count == 0) {
		rr_net_commit_ok_t ok = {ref.request_id, 0};

		drop_session(srv, s);
		rr_net_commit_ok_encode(&ok, req->reply->body);
		req->reply->type = RR_NET_FRAME_COMMIT_OK;
		req->reply->len = RR_NET_COMMIT_OK_BYTES;
		rr_srvcl_complete(srv, req);
		return;
	}

	uint64_t index = 0;
	uint16_t veto = rr_srvhook_commit_before(s->group, req, RR_EXT_COMMIT_TXN, s->count, s->len);

	if (veto != 0) {
		hook_txn_abort(s, RR_EXT_ABORT_ERROR);
		drop_session(srv, s);
		rr_srvhook_commit_after(req, veto);
		reply_error(srv, req, ref.request_id, veto);
		return;
	}

	rr_status_t st = rr_srvgroup_commit(s->group, req->session_id, ++srv->txn_seq, s->count, s->buf,
	                                    s->len, &index);

	if (retryable(st)) {
		srv->txn_seq--;
		rr_srvhook_commit_after(req, RR_NET_ERR_BUSY);
		reply_error(srv, req, ref.request_id, RR_NET_ERR_BUSY);
		return;
	}

	rr_server_group_t *g = s->group;

	drop_session(srv, s);

	if (st == RR_ERR_DENIED) {
		rr_srvhook_commit_after(req, RR_NET_ERR_TXN_ABORTED);
		reply_error(srv, req, ref.request_id, RR_NET_ERR_TXN_ABORTED);
		return;
	}

	if (st != RR_OK) {
		rr_srvhook_commit_after(req, RR_NET_ERR_INTERNAL);
		rr_srvcl_reply_status(srv, st, ref.request_id, req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	wait_for_apply(g, req, ref.request_id, index);
}

static void handle_rollback(struct rr_server *srv, client_req_t *req)
{
	rr_net_txn_ref_t ref;

	if (rr_net_txn_ref_decode(req->body, req->len, &ref) != RR_OK) {
		reply_error(srv, req, rr_srvcl_request_id(req->body, req->len), RR_NET_ERR_BAD_REQUEST);
		return;
	}

	if (!zero_id(ref.id)) {
		rr_srvdecide_handle(srv, req, false, ref.id, ref.request_id);
		return;
	}

	txn_session_t *s = find(srv, req->session_id);

	if (s != NULL) {
		hook_txn_abort(s, RR_EXT_ABORT_ROLLBACK);
		drop_session(srv, s);
	}

	rr_net_rollback_ok_encode(ref.request_id, req->reply->body);
	req->reply->type = RR_NET_FRAME_ROLLBACK_OK;
	req->reply->len = RR_NET_ROLLBACK_OK_BYTES;
	rr_srvcl_complete(srv, req);
}

/* A client that did not get the id of its prepared transaction asks for it again. */
static bool repeats_prepare(const rr_server_group_t *g, const client_req_t *req,
                            const txn_session_t *s)
{
	uint8_t owner[RR_PRINCIPAL_HASH_BYTES];
	uint64_t txn = 0;

	return rr_principal_hash((const uint8_t *) req->principal, strlen(req->principal), owner) ==
	           RR_OK &&
	       rr_apply_prepared_match(g->replay.apply, owner, s->buf, s->len, s->count, &txn);
}

static void handle_prepare(struct rr_server *srv, client_req_t *req)
{
	txn_session_t *s = find(srv, req->session_id);
	rr_server_group_t *g =
	    s != NULL ? s->group : rr_server_group_find_data(srv, RR_GROUP_DEFAULT_ID);
	uint32_t rid = 0;

	if (rr_net_prepare_decode(req->body, req->len, &rid) != RR_OK) {
		reply_error(srv, req, rr_srvcl_request_id(req->body, req->len), RR_NET_ERR_BAD_REQUEST);
		return;
	}

	if (s == NULL && g == NULL) {
		rr_srvcl_redirect_elsewhere(srv, RR_GROUP_DEFAULT_ID, rid, req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (g != NULL && !rr_consensus_is_leader(g->consensus)) {
		rr_srvcl_redirect_group(g, rid, req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (s == NULL) {
		reply_error(srv, req, rid, RR_NET_ERR_TXN_UNKNOWN);
		return;
	}

	if (s->aborted || g == NULL) {
		drop_session(srv, s);
		reply_error(srv, req, rid, RR_NET_ERR_TXN_ABORTED);
		return;
	}

	size_t plen = strlen(req->principal);

	if (s->count == 0 || plen == 0) {
		reply_error(srv, req, rid, RR_NET_ERR_BAD_REQUEST);
		return;
	}

	uint64_t size = RR_TXN_PAYLOAD_FIXED_BYTES + RR_PRINCIPAL_HASH_BYTES + s->len;

	if (!rr_srvprepared_room(g, size) && !repeats_prepare(g, req, s)) {
		reply_error(srv, req, rid, RR_NET_ERR_LIMIT);
		return;
	}

	uint64_t index = 0;
	uint16_t veto =
	    rr_srvhook_commit_before(s->group, req, RR_EXT_COMMIT_PREPARE, s->count, s->len);

	if (veto != 0) {
		hook_txn_abort(s, RR_EXT_ABORT_ERROR);
		drop_session(srv, s);
		rr_srvhook_commit_after(req, veto);
		reply_error(srv, req, rid, veto);
		return;
	}

	rr_status_t st = rr_srvgroup_prepare(g, req->principal, req->session_id, ++srv->txn_seq,
	                                     s->count, s->buf, s->len, &index);

	if (retryable(st)) {
		srv->txn_seq--;
		rr_srvhook_commit_after(req, RR_NET_ERR_BUSY);
		reply_error(srv, req, rid, RR_NET_ERR_BUSY);
		return;
	}

	drop_session(srv, s);

	if (st == RR_ERR_DENIED) {
		rr_srvhook_commit_after(req, RR_NET_ERR_TXN_ABORTED);
		reply_error(srv, req, rid, RR_NET_ERR_TXN_ABORTED);
		return;
	}

	if (st != RR_OK) {
		rr_srvhook_commit_after(req, RR_NET_ERR_INTERNAL);
		rr_srvcl_reply_status(srv, st, rid, req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	g->prepare_pending_count++;
	g->prepare_pending_bytes += size;
	wait_for_apply(g, req, rid, index);
	req->wait_kind = RR_SRVCL_WAIT_PREPARE;
	req->pending_bytes = size;
}

/* A message in a transaction. Returns an error code, or 0 with *status set. */
static uint16_t stage_message(struct rr_server *srv, txn_session_t *s,
                              const rr_net_publish_msg_t *m, uint32_t topic_id, uint32_t tag,
                              uint8_t *status)
{
	const rr_global_config_t *g = &srv->cfg.global;
	size_t add = RR_TXN_MSG_PREFIX_BYTES + m->record_len;

	*status = RR_NET_MSG_OK;

	if (txn_ids_add(&s->ids, m->rec.idem_key) == RR_ERR_EXISTS) {
		*status = RR_NET_MSG_CONFLICT;
		return 0;
	}

	if (s->count + 1u > g->txn_max_messages || s->len + add > g->txn_max_bytes) {
		return RR_NET_ERR_TXN_TOO_LARGE;
	}

	if (srv->txn_staged_bytes + add > g->txn_staging_bytes) {
		return RR_NET_ERR_BUSY;
	}

	if (append_staged(s, topic_id, m->record_bytes, m->record_len, tag) != RR_OK) {
		return RR_NET_ERR_BUSY;
	}

	s->count++;
	srv->txn_staged_bytes += add;
	return 0;
}

/*
 * A message whose topic this node did not know aborted its transaction, and the request waited for
 * current cluster state: UNKNOWN_TOPIC only for a topic that does not exist, else BUSY (retry the
 * transaction).
 */
static void answer_missed(struct rr_server *srv, client_req_t *req, uint32_t rid)
{
	uint32_t id = 0;
	bool exists = rr_apply_find_topic_name(srv->cluster.replay.apply, req->name, &id) == RR_OK;

	reply_error(srv, req, rid, exists ? RR_NET_ERR_BUSY : RR_NET_ERR_UNKNOWN_TOPIC);
}

static void publish_in_txn(struct rr_server *srv, client_req_t *req, const rr_net_publish_t *head,
                           rr_net_publish_iter_t *it)
{
	if (req->txn_missed) {
		answer_missed(srv, req, head->request_id);
		return;
	}

	txn_session_t *s = find(srv, req->session_id);
	rr_server_group_t *group =
	    s != NULL ? s->group : rr_server_group_find_data(srv, RR_GROUP_DEFAULT_ID);
	uint8_t statuses[RR_NET_PUBLISH_COUNT_MAX];
	uint16_t code = 0;
	rr_ext_verdict_t verdict;
	bool rejected = false;
	bool missed = false;

	if (s == NULL && group == NULL) {
		rr_srvcl_redirect_elsewhere(srv, RR_GROUP_DEFAULT_ID, head->request_id, req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (group != NULL && !rr_consensus_is_leader(group->consensus)) {
		rr_srvcl_redirect_group(group, head->request_id, req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (s == NULL) {
		reply_error(srv, req, head->request_id, RR_NET_ERR_TXN_UNKNOWN);
		return;
	}

	if (s->aborted || group == NULL) {
		reply_error(srv, req, head->request_id, RR_NET_ERR_TXN_ABORTED);
		return;
	}

	for (uint16_t i = 0; i < head->count && code == 0; i++) {
		rr_server_group_t *g = NULL;
		rr_net_publish_msg_t m;
		rr_ext_publish_event_t pev = {0};
		uint32_t topic_id = 0;

		if (rr_net_publish_next(it, &m) != RR_OK) {
			code = RR_NET_ERR_BAD_REQUEST;
			break;
		}

		code = rr_srvhook_publish_before(srv, s->group, req, &m, true, &pev);

		if (code == 0) {
			code =
			    rr_srvcl_topic_access(srv, req->principal, m.topic, RR_ACL_PUBLISH, &topic_id, &g);
		}

		if (code == 0 && topic_id == 0) {
			missed = true;
			memcpy(req->name, m.topic, strlen(m.topic) + 1u);
		}

		if (code == 0 && topic_id != 0 && g != s->group) {
			code = RR_NET_ERR_TXN_GROUPS;
		}

		if (code == 0) {
			code = check_message(s->group, &m, topic_id);
		}

		if (code == 0) {
			uint32_t tag = 0;

			if (rr_srvhook_validate(srv, s->group, req, &m, true, topic_id, &verdict, &tag)) {
				rejected = true;
				code = RR_NET_ERR_DENIED;
			} else {
				code = stage_message(srv, s, &m, topic_id, tag, &statuses[i]);
			}
		}

		int result = code != 0 ? (int) code : 0;

		if (code == 0 && statuses[i] == RR_NET_MSG_CONFLICT) {
			result = RR_EXT_RESULT_CONFLICT;
		}

		rr_srvhook_publish_after(srv, &pev, topic_id, result);
	}

	if (code == 0 && rr_net_publish_finish(it) != RR_OK) {
		code = RR_NET_ERR_BAD_REQUEST;
	}

	if (code != 0) {
		hook_txn_abort(s, RR_EXT_ABORT_ERROR);
		abort_session(srv, s);

		if (missed && code == RR_NET_ERR_UNKNOWN_TOPIC &&
		    rr_srvtwait_unknown(srv, req, head->request_id)) {
			req->txn_missed = true;
		} else if (rejected) {
			rr_srvhook_reject_reply(req, head->request_id, &verdict);
			rr_srvcl_complete(srv, req);
		} else {
			reply_error(srv, req, head->request_id, code);
		}

		return;
	}

	size_t len = 0;

	rr_net_publish_ok_encode(head->request_id, statuses, head->count, req->reply->body, &len);
	req->reply->type = RR_NET_FRAME_PUBLISH_OK;
	req->reply->len = len;
	rr_srvcl_complete(srv, req);
}

/* A message with no transaction: its own transaction of one message. */
static void publish_alone(struct rr_server *srv, client_req_t *req, const rr_net_publish_t *head,
                          rr_net_publish_iter_t *it)
{
	rr_server_group_t *g = NULL;
	rr_net_publish_msg_t m;
	uint32_t topic_id = 0;
	uint32_t elsewhere = 0;
	uint16_t access = 0;
	bool reply = head->ack == RR_NET_ACK_COMMIT;
	uint16_t code = head->count != 1 ? RR_NET_ERR_BAD_REQUEST : 0;

	rr_ext_publish_event_t pev = {0};
	rr_ext_verdict_t verdict;
	uint32_t tag = 0;
	bool rejected = false;

	if (code == 0 && (rr_net_publish_next(it, &m) != RR_OK || rr_net_publish_finish(it) != RR_OK)) {
		code = RR_NET_ERR_BAD_REQUEST;
	}

	if (code == 0) {
		access = rr_srvcl_topic_route(srv, req->principal, m.topic, RR_ACL_PUBLISH, &topic_id, &g,
		                              &elsewhere);
	} else {
		g = rr_server_group_find_data(srv, RR_GROUP_DEFAULT_ID);
		elsewhere = g == NULL ? RR_GROUP_DEFAULT_ID : 0;
	}

	if (elsewhere != 0) {
		rr_srvcl_redirect_elsewhere(srv, elsewhere, head->request_id, req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (g != NULL && !rr_consensus_is_leader(g->consensus)) {
		rr_srvcl_redirect_group(g, head->request_id, req->reply);
		rr_srvcl_complete(srv, req);
		return;
	}

	if (code == 0 && access == 0 && topic_id == 0 &&
	    rr_srvtwait_unknown(srv, req, head->request_id)) {
		return;
	}

	if (code == 0) {
		code = rr_srvhook_publish_before(srv, g, req, &m, false, &pev);
	}

	if (code == 0) {
		code = access;
	}

	if (code == 0) {
		code = g != NULL ? check_message(g, &m, topic_id) : RR_NET_ERR_INTERNAL;
	}

	if (code == 0 && rr_srvhook_validate(srv, g, req, &m, false, topic_id, &verdict, &tag)) {
		rejected = true;
		code = RR_NET_ERR_DENIED;
	}

	uint8_t *buf = NULL;
	uint64_t index = 0;

	if (code == 0) {
		buf = rr_alloc(RR_MEM_TXN, RR_TXN_MSG_PREFIX_BYTES + m.record_len);

		if (buf == NULL) {
			code = RR_NET_ERR_BUSY;
		}
	}

	if (code == 0) {
		rr_put_le32(buf, topic_id);
		memcpy(buf + RR_TXN_MSG_PREFIX_BYTES, m.record_bytes, m.record_len);

		if (tag != 0) {
			rr_put_le32(buf + RR_TXN_MSG_PREFIX_BYTES + RR_RECORD_TAG_OFFSET, tag);
		}

		code = rr_srvhook_commit_before(g, req, RR_EXT_COMMIT_ALONE, 1,
		                                RR_TXN_MSG_PREFIX_BYTES + m.record_len);
	}

	if (code == 0 && buf != NULL) {
		rr_status_t st = rr_srvgroup_commit(g, req->session_id, ++srv->txn_seq, 1, buf,
		                                    RR_TXN_MSG_PREFIX_BYTES + m.record_len, &index);

		if (st == RR_OK) {
			code = 0;
		} else if (st == RR_ERR_DENIED) {
			srv->txn_seq--;
			rr_srvhook_commit_after(req, RR_NET_ERR_NO_LEADER);
			rr_srvhook_publish_after(srv, &pev, topic_id, RR_NET_ERR_NO_LEADER);
			rr_srvcl_redirect_group(g, head->request_id, req->reply);
			rr_srvcl_complete(srv, req);
			rr_free(buf);
			return;
		} else {
			srv->txn_seq--;
			code = retryable(st) ? RR_NET_ERR_BUSY : RR_NET_ERR_INTERNAL;
		}
	}

	rr_free(buf);

	if (code != 0) {
		rr_srvhook_commit_after(req, code);
		rr_srvhook_publish_after(srv, &pev, topic_id, code);

		if (reply && rejected) {
			rr_srvhook_reject_reply(req, head->request_id, &verdict);
			rr_srvcl_complete(srv, req);
		} else if (reply) {
			reply_error(srv, req, head->request_id, code);
		} else {
			none_reject(srv, code);
			rr_srvcl_complete(srv, req);
		}

		return;
	}

	rr_srvhook_publish_after(srv, &pev, topic_id, 0);

	if (reply) {
		wait_for_apply(g, req, head->request_id, index);
	} else {
		req->index = index;
		rr_srvhook_commit_after(req, 0);
		rr_srvcl_complete(srv, req);
	}
}

static void handle_publish(struct rr_server *srv, client_req_t *req)
{
	rr_net_publish_t head;
	rr_net_publish_iter_t it;

	if (rr_net_publish_decode(req->body, req->len, &head, &it) != RR_OK) {
		reply_error(srv, req, rr_srvcl_request_id(req->body, req->len), RR_NET_ERR_BAD_REQUEST);
		return;
	}

	if (head.mode == RR_NET_PUBLISH_IN_TXN) {
		publish_in_txn(srv, req, &head, &it);
	} else {
		publish_alone(srv, req, &head, &it);
	}
}

void rr_srvtxn_handle(struct rr_server *srv, client_req_t *req)
{
	txn_session_t *s = NULL;

	switch (req->type) {
		case RR_SRVCL_CLOSE:
			s = find(srv, req->session_id);

			if (s != NULL) {
				hook_txn_abort(s, RR_EXT_ABORT_DISCONNECT);
				drop_session(srv, s);
			}

			rr_srvcl_complete(srv, req);
			break;
		case RR_NET_FRAME_BEGIN:
			handle_begin(srv, req);
			break;
		case RR_NET_FRAME_PUBLISH:
			handle_publish(srv, req);
			break;
		case RR_NET_FRAME_COMMIT:
			handle_commit(srv, req);
			break;
		case RR_NET_FRAME_PREPARE:
			handle_prepare(srv, req);
			break;
		default:
			handle_rollback(srv, req);
			break;
	}
}

/* The commit entry is applied: tell the client. */
static void answer_commit(struct rr_server *srv, client_req_t *req)
{
	rr_srvhook_commit_after(req, 0);

	if (req->wait_kind == RR_SRVCL_WAIT_PREPARE) {
		rr_net_txn_ref_t ref = {.request_id = req->request_id};

		uint64_t txn = 0;

		rr_srvprepared_release(req);

		if (rr_apply_take_prepare(req->group->replay.apply, req->index, &txn) != RR_OK) {
			reply_error(srv, req, req->request_id, RR_NET_ERR_CONFLICT);
			return;
		}

		rr_net_txn_id_make(req->group->id, txn, ref.id);
		rr_net_prepare_ok_encode(&ref, req->reply->body);
		req->reply->type = RR_NET_FRAME_PREPARE_OK;
		req->reply->len = RR_NET_PREPARE_OK_BYTES;
		rr_srvcl_complete(srv, req);
		return;
	}

	if (req->wait_kind == RR_SRVCL_WAIT_DECIDE) {
		rr_srvdecide_answer(srv, req);
		return;
	}

	uint32_t dropped = 0;
	bool rejected = false;

	rr_apply_take_result(req->group->replay.apply, req->index, &dropped, &rejected);

	if (req->type == RR_NET_FRAME_COMMIT) {
		rr_net_commit_ok_t ok = {req->request_id, req->index};

		rr_net_commit_ok_encode(&ok, req->reply->body);
		req->reply->type = RR_NET_FRAME_COMMIT_OK;
		req->reply->len = RR_NET_COMMIT_OK_BYTES;
	} else {
		uint8_t status = dropped > 0 ? RR_NET_MSG_CONFLICT : RR_NET_MSG_OK;
		size_t len = 0;

		rr_net_publish_ok_encode(req->request_id, &status, 1, req->reply->body, &len);
		req->reply->type = RR_NET_FRAME_PUBLISH_OK;
		req->reply->len = len;
	}

	rr_srvcl_complete(srv, req);
}

/*
 * Raft thread. A wait has no deadline: its entry is applied here or cut from the log (lost). Only a
 * cut entry answers BUSY: it was not taken.
 */
static void answer_waits(rr_server_group_t *g)
{
	uint64_t applied = rr_consensus_applied_index(g->consensus);

	while (g->cl_wait_head != NULL) {
		client_req_t *req = g->cl_wait_head;

		if (!req->lost && applied >= req->index) {
			g->cl_wait_head = req->wait_next;
			answer_commit(g->srv, req);
		} else if (req->lost) {
			g->cl_wait_head = req->wait_next;
			rr_srvprepared_release(req);
			rr_srvhook_commit_after(req, RR_NET_ERR_BUSY);
			reply_error(g->srv, req, req->request_id, RR_NET_ERR_BUSY);
		} else {
			break;
		}
	}

	if (g->cl_wait_head == NULL) {
		g->cl_wait_tail = NULL;
	}
}

static bool stages_topic(const txn_session_t *s, uint32_t topic_id)
{
	size_t pos = 0;

	while (pos < s->len) {
		rr_record_t rec;
		size_t used = 0;

		if (s->len - pos < RR_TXN_MSG_PREFIX_BYTES) {
			return false;
		}

		if (rr_get_le32(s->buf + pos) == topic_id) {
			return true;
		}

		pos += RR_TXN_MSG_PREFIX_BYTES;

		if (rr_record_decode(s->buf + pos, s->len - pos, &rec, &used) != RR_OK) {
			return false;
		}

		pos += used;
	}

	return false;
}

size_t rr_srvtxn_count_topic(const struct rr_server *srv, uint32_t topic_id)
{
	size_t n = 0;

	for (size_t b = 0; b < RR_SERVER_TXN_BUCKETS; b++) {
		for (const txn_session_t *s = srv->txn_sessions[b]; s != NULL; s = s->next) {
			n += !s->aborted && stages_topic(s, topic_id) ? 1u : 0u;
		}
	}

	return n;
}

size_t rr_srvtxn_abort_topic(struct rr_server *srv, uint32_t topic_id)
{
	size_t n = 0;

	for (size_t b = 0; b < RR_SERVER_TXN_BUCKETS; b++) {
		for (txn_session_t *s = srv->txn_sessions[b]; s != NULL; s = s->next) {
			if (!s->aborted && stages_topic(s, topic_id)) {
				hook_txn_abort(s, RR_EXT_ABORT_ERROR);
				abort_session(srv, s);
				n++;
			}
		}
	}

	return n;
}

void rr_srvtxn_tick(struct rr_server *srv)
{
	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		answer_waits(g);
		rr_srvprepared_tick(g);
	}

	uint64_t now = now_us();

	for (size_t b = 0; b < RR_SERVER_TXN_BUCKETS; b++) {
		for (txn_session_t *s = srv->txn_sessions[b]; s != NULL; s = s->next) {
			if (s->aborted) {
				continue;
			}

			bool leader = rr_consensus_is_leader(s->group->consensus);

			if (!leader || now > s->deadline_us) {
				hook_txn_abort(s, leader ? RR_EXT_ABORT_TIMEOUT : RR_EXT_ABORT_LEADER);
				abort_session(srv, s);
			}
		}
	}
}

/* The outcome of each wait is not known here: its connection ends with no reply. */
static void drop_waits(rr_server_group_t *g)
{
	while (g->cl_wait_head != NULL) {
		client_req_t *req = g->cl_wait_head;

		g->cl_wait_head = req->wait_next;
		rr_srvprepared_release(req);
		rr_srvhook_commit_after(req, RR_EXT_RESULT_UNKNOWN);
		rr_srvcl_set_end(req->reply);
		rr_srvcl_complete(g->srv, req);
	}

	g->cl_wait_tail = NULL;
}

void rr_srvtxn_close_group(rr_server_group_t *g)
{
	struct rr_server *srv = g->srv;

	drop_waits(g);

	for (size_t b = 0; b < RR_SERVER_TXN_BUCKETS; b++) {
		for (txn_session_t *s = srv->txn_sessions[b]; s != NULL; s = s->next) {
			if (s->group == g) {
				hook_txn_abort(s, RR_EXT_ABORT_ERROR);
				abort_session(srv, s);
				s->group = NULL;
			}
		}
	}
}

void rr_srvtxn_close(struct rr_server *srv)
{
	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		drop_waits(g);
	}

	for (size_t b = 0; b < RR_SERVER_TXN_BUCKETS; b++) {
		while (srv->txn_sessions[b] != NULL) {
			drop_session(srv, srv->txn_sessions[b]);
		}
	}
}
