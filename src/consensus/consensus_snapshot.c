#include <string.h>

#include "consensus_internal.h"
#include "ratchet/consensus/consensus.h"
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

/* The receiving side is not built: say no, with the offset 0, so that the leader starts again. */
rr_status_t rr_cons_recv_snapshot_req(rr_consensus_t *c, int32_t from, const rr_consensus_msg_t *m)
{
	rr_consensus_msg_t out;

	memset(&out, 0, sizeof(out));
	out.type = RR_CONSENSUS_SNAPSHOT_RESP;
	out.term = (uint64_t) raft_get_current_term(c->raft);
	out.msg_id = m->msg_id;
	out.snapshot_index = m->snapshot_index;
	out.last_chunk = m->last_chunk;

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
