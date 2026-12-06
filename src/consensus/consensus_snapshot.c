/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "consensus_internal.h"
#include "ratchet/consensus/consensus.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"

static rr_cons_snap_peer_t *snap_peer(rr_consensus_t *c, int32_t id, bool create)
{
	rr_cons_snap_peer_t *free_slot = NULL;

	if (c->snap_peers == NULL) {
		if (!create) {
			return NULL;
		}

		c->snap_peers = rr_zalloc(RR_MEM_CONSENSUS, RR_CONSENSUS_PEERS_MAX, sizeof(*c->snap_peers));

		if (c->snap_peers == NULL) {
			return NULL;
		}
	}

	for (size_t i = 0; i < RR_CONSENSUS_PEERS_MAX; i++) {
		rr_cons_snap_peer_t *p = &c->snap_peers[i];

		if (p->used && p->id == id) {
			return p;
		}

		if (!p->used && free_slot == NULL) {
			free_slot = p;
		}
	}

	if (create && free_slot != NULL) {
		memset(free_slot, 0, sizeof(*free_slot));
		free_slot->used = true;
		free_slot->id = id;
	}

	return create ? free_slot : NULL;
}

void rr_cons_snap_forget(rr_consensus_t *c, int32_t id)
{
	rr_cons_snap_peer_t *p = snap_peer(c, id, false);

	if (p != NULL) {
		memset(p, 0, sizeof(*p));
	}
}

void rr_cons_snap_free(rr_consensus_t *c)
{
	rr_free(c->snap_peers);
	rr_free(c->snap_buf);
	c->snap_peers = NULL;
	c->snap_buf = NULL;
}

/* One chunk per peer at a time: the library would send the whole stream in one call otherwise. */
int rr_cons_get_snapshot_chunk(raft_server_t *raft, void *udata, raft_node_t *node,
                               raft_size_t offset, raft_snapshot_chunk_t *chunk)
{
	rr_consensus_t *c = udata;
	int32_t id = (int32_t) raft_node_get_id(node);
	uint64_t now = 0;
	size_t len = 0;
	bool last = false;

	if (c->ops.snapshot_chunk == NULL) {
		return RAFT_ERR_DONE;
	}

	rr_cons_snap_peer_t *p = snap_peer(c, id, true);

	if (p == NULL) {
		return RAFT_ERR_DONE;
	}

	now = c->ops.monotonic_us(c->ops.ctx);

	if (p->waiting && now < p->until_us) {
		return RAFT_ERR_DONE;
	}

	if (c->snap_buf == NULL) {
		c->snap_buf = rr_alloc(RR_MEM_CONSENSUS, RR_CONSENSUS_SNAPSHOT_CHUNK_MAX);

		if (c->snap_buf == NULL) {
			return RAFT_ERR_DONE;
		}
	}

	rr_status_t st = c->ops.snapshot_chunk(
	    c->ops.ctx, id, (uint64_t) raft_get_snapshot_last_idx(raft), (uint64_t) offset, c->snap_buf,
	    RR_CONSENSUS_SNAPSHOT_CHUNK_MAX, &len, &last);

	if (st != RR_OK || len > RR_CONSENSUS_SNAPSHOT_CHUNK_MAX) {
		return RAFT_ERR_DONE;
	}

	chunk->offset = offset;
	chunk->data = c->snap_buf;
	chunk->len = len;
	chunk->last_chunk = last ? 1 : 0;

	return 0;
}

int rr_cons_send_snapshot(raft_server_t *raft, void *udata, raft_node_t *node,
                          raft_snapshot_req_t *req)
{
	rr_consensus_t *c = udata;
	int32_t to = (int32_t) raft_node_get_id(node);
	rr_consensus_msg_t msg;

	RR_UNUSED(raft);
	memset(&msg, 0, sizeof(msg));
	msg.type = RR_CONSENSUS_SNAPSHOT_REQ;
	msg.term = (uint64_t) req->term;
	msg.leader_id = (int32_t) req->leader_id;
	msg.msg_id = (uint64_t) req->msg_id;
	msg.snapshot_index = (uint64_t) req->snapshot_index;
	msg.snapshot_term = (uint64_t) req->snapshot_term;
	msg.chunk_offset = (uint64_t) req->chunk.offset;
	msg.chunk = req->chunk.data;
	msg.chunk_len = (uint32_t) req->chunk.len;
	msg.last_chunk = req->chunk.last_chunk != 0;

	if (c->ops.send(c->ops.ctx, to, &msg) != RR_OK) {
		return RAFT_ERR_SHUTDOWN;
	}

	rr_cons_snap_peer_t *p = snap_peer(c, to, true);

	if (p != NULL) {
		p->waiting = true;
		p->until_us = c->ops.monotonic_us(c->ops.ctx) + RR_CONSENSUS_SNAPSHOT_WAIT_US;
	}

	return 0;
}

int rr_cons_store_snapshot_chunk(raft_server_t *raft, void *udata, raft_index_t snapshot_index,
                                 raft_size_t offset, raft_snapshot_chunk_t *chunk)
{
	rr_consensus_t *c = udata;

	RR_UNUSED(raft);

	if (c->ops.snapshot_store == NULL) {
		return RAFT_ERR_MISUSE;
	}

	return c->ops.snapshot_store(c->ops.ctx, (uint64_t) snapshot_index, (uint64_t) offset,
	                             chunk->data, (size_t) chunk->len, chunk->last_chunk != 0) == RR_OK
	           ? 0
			   : RAFT_ERR_MISUSE;
}

int rr_cons_clear_snapshot(raft_server_t *raft, void *udata)
{
	rr_consensus_t *c = udata;

	RR_UNUSED(raft);

	if (c->ops.snapshot_clear != NULL) {
		c->ops.snapshot_clear(c->ops.ctx);
	}

	return 0;
}

static bool member_listed(const rr_consensus_member_t *list, size_t n, int32_t id)
{
	for (size_t i = 0; i < n; i++) {
		if (list[i].id == id) {
			return true;
		}
	}

	return false;
}

/* Swap the group state for the one in the snapshot. This node stays in the list. */
static rr_status_t install(rr_consensus_t *c, uint64_t idx, uint64_t term,
                           const rr_consensus_member_t *in, size_t n)
{
	rr_consensus_member_t nm[RR_CONSENSUS_MEMBERS_MAX];
	int32_t old_peers[RR_CONSENSUS_PEERS_MAX];
	size_t old_n = c->peer_count;
	size_t nn = n;

	if (n > RR_CONSENSUS_MEMBERS_MAX) {
		return RR_ERR_INVALID;
	}

	memcpy(nm, in, n * sizeof(*nm));

	/* The snapshot may predate the entry that added this node. */
	if (!member_listed(nm, nn, c->self_id)) {
		bool found = false;

		for (size_t i = 0; i < c->member_count && nn < RR_CONSENSUS_MEMBERS_MAX; i++) {
			if (c->members[i].id == c->self_id) {
				nm[nn++] = c->members[i];
				found = true;
			}
		}

		if (!found) {
			return RR_ERR_INVALID;
		}
	}

	memcpy(old_peers, c->peers, old_n * sizeof(*old_peers));

	int e = raft_begin_load_snapshot(c->raft, (raft_term_t) term, (raft_index_t) idx);

	if (e != 0) {
		return rr_cons_map_error(e);
	}

	/* A peer that stays gets no event: the link to the leader carries the answer. */
	for (size_t i = 0; i < old_n; i++) {
		rr_consensus_member_t gone;

		rr_cons_peer_remove(c, old_peers[i]);

		if (!member_listed(nm, nn, old_peers[i])) {
			memset(&gone, 0, sizeof(gone));
			gone.id = old_peers[i];
			rr_cons_member_event(c, 0, &gone);
		}
	}

	memcpy(c->members, nm, nn * sizeof(*nm));
	c->member_count = nn;

	for (size_t i = 0; i < nn; i++) {
		if (nm[i].id == c->self_id) {
			raft_node_set_voting(raft_get_my_node(c->raft), nm[i].voting ? 1 : 0);
			continue;
		}

		rr_status_t st = rr_cons_add_node(c, &nm[i], 0);

		if (st != RR_OK) {
			return st;
		}

		rr_cons_member_event(c, 1, &nm[i]);
	}

	raft_end_load_snapshot(c->raft);
	raft_set_log_floor(c->raft, (raft_index_t) idx + 1);

	return RR_OK;
}

int rr_cons_load_snapshot(raft_server_t *raft, void *udata, raft_term_t term, raft_index_t index)
{
	rr_consensus_t *c = udata;
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	size_t count = 0;

	/* Refuse before the disk changes: after that there is no way back. */
	if (c->ops.snapshot_load == NULL || term <= 0 || index <= 0 ||
	    index < raft_get_last_applied_idx(raft) || index < raft_get_current_idx(raft) ||
	    index <= raft_get_snapshot_last_idx(raft)) {
		return RAFT_ERR_MISUSE;
	}

	rr_status_t st = c->ops.snapshot_load(c->ops.ctx, (uint64_t) index, (uint64_t) term, members,
	                                      RR_CONSENSUS_MEMBERS_MAX, &count);

	/* RR_ERR_IO: the op changed the node before it failed, so there is no way back. */
	if (st == RR_ERR_IO) {
		RR_LOG_ERROR("the snapshot at index %llu failed after the old state was gone",
		             (unsigned long long) index);
		c->failed = true;

		return RAFT_ERR_SHUTDOWN;
	}

	if (st != RR_OK) {
		return RAFT_ERR_MISUSE;
	}

	if (install(c, (uint64_t) index, (uint64_t) term, members, count) != RR_OK) {
		RR_LOG_ERROR("the snapshot at index %llu was stored but the group state could not follow",
		             (unsigned long long) index);
		c->failed = true;

		return RAFT_ERR_SHUTDOWN;
	}

	return 0;
}

/* Without the store op the answer is no, with the offset 0, so that the leader starts again. */
rr_status_t rr_cons_recv_snapshot_req(rr_consensus_t *c, int32_t from, const rr_consensus_msg_t *m)
{
	rr_consensus_msg_t out;
	raft_snapshot_resp_t resp;

	memset(&out, 0, sizeof(out));
	memset(&resp, 0, sizeof(resp));
	out.type = RR_CONSENSUS_SNAPSHOT_RESP;
	out.term = (uint64_t) raft_get_current_term(c->raft);
	out.msg_id = m->msg_id;
	out.snapshot_index = m->snapshot_index;
	out.last_chunk = m->last_chunk;

	if (c->ops.snapshot_store != NULL) {
		raft_snapshot_req_t req;
		raft_node_t *node = raft_get_node(c->raft, (raft_node_id_t) from);

		memset(&req, 0, sizeof(req));
		req.term = (raft_term_t) m->term;
		req.leader_id = (raft_node_id_t) m->leader_id;
		req.msg_id = (raft_msg_id_t) m->msg_id;
		req.snapshot_index = (raft_index_t) m->snapshot_index;
		req.snapshot_term = (raft_term_t) m->snapshot_term;
		req.chunk.offset = (raft_size_t) m->chunk_offset;
		req.chunk.data = (void *) (uintptr_t) m->chunk; /* the library only reads it */
		req.chunk.len = (raft_size_t) m->chunk_len;
		req.chunk.last_chunk = m->last_chunk;

		if (node == NULL) {
			return RR_ERR_INVALID;
		}

		/* The library may free the node while it loads: do not use it after this call. */
		if (raft_recv_snapshot(c->raft, node, &req, &resp) == RAFT_ERR_SHUTDOWN) {
			c->failed = true;

			return RR_ERR_IO;
		}

		out.term = (uint64_t) resp.term;
		out.chunk_offset = (uint64_t) resp.offset;
		out.success = resp.success ? 1u : 0u;
		out.last_chunk = resp.last_chunk ? 1u : 0u;
	}

	return c->ops.send(c->ops.ctx, from, &out);
}

rr_status_t rr_cons_recv_snapshot_resp(rr_consensus_t *c, raft_node_t *node,
                                       const rr_consensus_msg_t *m)
{
	raft_snapshot_resp_t resp = {.msg_id = (raft_msg_id_t) m->msg_id,
	                             .snapshot_index = (raft_index_t) m->snapshot_index,
	                             .term = (raft_term_t) m->term,
	                             .offset = (raft_size_t) m->chunk_offset,
	                             .success = m->success,
	                             .last_chunk = m->last_chunk};
	rr_cons_snap_peer_t *p = snap_peer(c, (int32_t) raft_node_get_id(node), false);

	if (p != NULL) {
		if (m->success != 0) {
			p->waiting = false;
		} else {
			/* A refusal waits a short time: a peer that cannot take a snapshot is not flooded. */
			p->waiting = true;
			p->until_us = c->ops.monotonic_us(c->ops.ctx) + RR_CONSENSUS_SNAPSHOT_RETRY_US;
		}
	}

	return raft_recv_snapshot_response(c->raft, node, &resp) == 0 ? RR_OK : RR_ERR_IO;
}
