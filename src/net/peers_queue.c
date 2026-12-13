/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "net_peers_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/frame.h"
#include "ratchet/net/net_stats.h"

void rr_net_in_free(rr_net_in_t *item)
{
	if (item == NULL) {
		return;
	}

	rr_net_decoded_release(&item->decoded);
	rr_free(item->body);
	rr_free(item);
}

void rr_net_out_free_all(rr_net_link_t *l)
{
	while (l->out_head != NULL) {
		rr_net_out_t *o = l->out_head;

		l->out_head = o->next;
		rr_free(o);
	}

	l->out_tail = NULL;
	l->out_bytes = 0;
}

/* Put o at the end of the queue of l when the link is up and the queue has room. Frees o if not. */
static rr_status_t enqueue(rr_net_peers_t *p, rr_net_link_t *l, rr_net_out_t *o)
{
	if (rr_mutex_lock(&l->mu) != RR_OK) {
		rr_free(o);
		return RR_ERR_IO;
	}

	int keep = l->up && (l->out_bytes == 0 || l->out_bytes + o->len <= p->queue_bytes);

	if (keep) {
		if (l->out_tail != NULL) {
			l->out_tail->next = o;
		} else {
			l->out_head = o;
		}

		l->out_tail = o;
		l->out_bytes += o->len;
		RR_NET_COUNT_QUEUED(l->out_bytes);
	}

	rr_status_t st = rr_mutex_unlock(&l->mu);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot unlock a link, status %d", (int) st);
		return st;
	}

	if (keep) {
		rr_net_loop_post(l);
	} else {
		rr_free(o);
	}

	return RR_OK;
}

rr_status_t rr_net_peers_send(rr_net_peers_t *p, uint32_t group_id, int32_t to,
                              const rr_consensus_msg_t *msg)
{
	rr_net_link_t *l = rr_net_find_link(p, to);
	size_t size = 0;

	if (l == NULL || rr_net_msg_size(msg, &size) != RR_OK) {
		return RR_ERR_INVALID;
	}

	bool frag = size > p->frame_bytes;
	size_t head = frag ? 0 : RR_NET_FRAME_HEADER_BYTES;
	rr_net_out_t *o = rr_alloc(RR_MEM_NET, sizeof(*o) + head + size);
	size_t len = 0;

	if (o == NULL) {
		RR_LOG_WARN("a message to node %d is dropped: out of memory", (int) to);
		return RR_OK;
	}

	o->next = NULL;
	o->frag = frag;
	o->group_id = group_id;

	if (rr_net_msg_encode(msg, o->data + head, size, &len) != RR_OK) {
		rr_free(o);
		return RR_ERR_INVALID;
	}

	o->len = head + len;

	if (!frag) {
		rr_net_frame_header_encode_group(o->data, group_id, RR_NET_FRAME_CONSENSUS, o->data + head,
		                                 (uint32_t) len);
	}

	return enqueue(p, l, o);
}

rr_status_t rr_net_peers_send_aux(rr_net_peers_t *p, uint32_t group_id, int32_t to, uint8_t type,
                                  const uint8_t *body, size_t len)
{
	rr_net_link_t *l = rr_net_find_link(p, to);

	if (l == NULL || !rr_net_frame_is_aux(type) || len == 0 || len > RR_NET_AUX_BODY_MAX) {
		return RR_ERR_INVALID;
	}

	rr_net_out_t *o = rr_alloc(RR_MEM_NET, sizeof(*o) + RR_NET_FRAME_HEADER_BYTES + len);

	if (o == NULL) {
		RR_LOG_WARN("a frame to node %d is dropped: out of memory", (int) to);
		return RR_OK;
	}

	o->next = NULL;
	o->frag = false;
	o->group_id = group_id;
	o->len = RR_NET_FRAME_HEADER_BYTES + len;
	memcpy(o->data + RR_NET_FRAME_HEADER_BYTES, body, len);
	rr_net_frame_header_encode_group(o->data, group_id, type, o->data + RR_NET_FRAME_HEADER_BYTES,
	                                 (uint32_t) len);
	return enqueue(p, l, o);
}

void rr_net_peers_set_aux(rr_net_peers_t *p, rr_net_aux_fn fn, void *ctx)
{
	p->aux_fn = fn;
	p->aux_ctx = ctx;
}

uint64_t rr_net_peers_progress(rr_net_peers_t *p, int32_t id)
{
	rr_net_link_t *l = rr_net_find_link(p, id);

	return l != NULL ? atomic_load(&l->frag_seen) : 0;
}

bool rr_net_inbound_push(rr_net_peers_t *p, rr_net_in_t *item)
{
	if (rr_mutex_lock(&p->in_mu) != RR_OK) {
		return false;
	}

	bool ok = p->in_bytes == 0 || p->in_bytes + item->body_len <= p->queue_bytes;

	p->in_blocked = p->in_blocked || !ok;

	if (ok) {
		if (p->in_tail != NULL) {
			p->in_tail->next = item;
		} else {
			p->in_head = item;
		}

		p->in_tail = item;
		p->in_bytes += item->body_len;
		atomic_fetch_add(&p->in_count, 1);
	}

	rr_status_t st = rr_mutex_unlock(&p->in_mu);

	RR_UNUSED(st);

	if (ok && p->wake != NULL) {
		p->wake(p->wake_ctx);
	}

	return ok;
}

int rr_net_peers_has_inbound(rr_net_peers_t *p)
{
	return atomic_load(&p->in_count) != 0;
}

static rr_net_in_t *inbound_pop(rr_net_peers_t *p)
{
	rr_net_in_t *item = NULL;
	bool unblock = false;

	if (rr_mutex_lock(&p->in_mu) != RR_OK) {
		return NULL;
	}

	item = p->in_head;

	if (item != NULL) {
		p->in_head = item->next;

		if (p->in_head == NULL) {
			p->in_tail = NULL;
		}

		p->in_bytes -= item->body_len;
		atomic_fetch_sub(&p->in_count, 1);
		item->next = NULL;
		unblock = p->in_blocked;
		p->in_blocked = false;
	}

	rr_status_t st = rr_mutex_unlock(&p->in_mu);

	RR_UNUSED(st);

	/* A link holds a message that did not fit: its loop reads again now that there is room. */
	if (unblock) {
		rr_net_loop_wake_all(p);
	}

	return item;
}

rr_status_t rr_net_peers_drain(rr_net_peers_t *p, size_t max, rr_net_recv_fn fn, void *ctx)
{
	for (size_t i = 0; i < max; i++) {
		rr_net_in_t *item = inbound_pop(p);

		if (item == NULL) {
			break;
		}

		rr_status_t st = RR_OK;

		if (item->type == RR_NET_FRAME_CONSENSUS) {
			st = fn(ctx, item->group_id, item->from, &item->decoded.msg);
		} else if (p->aux_fn != NULL) {
			st = p->aux_fn(p->aux_ctx, item->group_id, item->from, item->type, item->body,
			               item->body_len);
		}

		int32_t from = item->from;

		rr_net_in_free(item);

		if (st == RR_ERR_INVALID) {
			rr_net_link_t *l = rr_net_find_link(p, from);

			RR_LOG_WARN("closing the link to node %d: it sent a message that was refused",
			            (int) from);

			if (l != NULL) {
				atomic_store(&l->kill, true);
				rr_net_loop_post(l);
			}
		} else if (st != RR_OK) {
			return st;
		}
	}

	return RR_OK;
}
