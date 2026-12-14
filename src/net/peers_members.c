/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "net_peers_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"

static rr_status_t lock_links(rr_net_peers_t *p)
{
	return rr_mutex_lock(&p->links_mu);
}

static void unlock_links(rr_net_peers_t *p)
{
	rr_status_t st = rr_mutex_unlock(&p->links_mu);

	RR_UNUSED(st);
}

/* True while the link is on the ready list of its loop: the loop still reads the slot. */
static bool on_ready_list(rr_net_link_t *l)
{
	rr_net_loop_t *lp = l->loop;

	if (rr_mutex_lock(&lp->mu) != RR_OK) {
		RR_LOG_ERROR("cannot lock the loop of the link to node %d", (int) l->id);
		return true;
	}

	bool on = l->on_ready;
	rr_status_t st = rr_mutex_unlock(&lp->mu);

	RR_UNUSED(st);
	return on;
}

/* Free the slots of removed links that their loop let go. Raft thread only. */
static void reap(rr_net_peers_t *p)
{
	for (size_t i = 0; i < p->link_count; i++) {
		rr_net_link_t *l = &p->links[i];

		if (!l->in_use || l->active || !atomic_load(&l->done) || on_ready_list(l)) {
			continue;
		}

		if (lock_links(p) == RR_OK) {
			rr_net_link_destroy(l);
			memset(l, 0, sizeof(*l));
			unlock_links(p);
		}
	}
}

static rr_net_link_t *free_slot(rr_net_peers_t *p)
{
	for (size_t i = 0; i < RR_NET_LINKS_MAX; i++) {
		if (!p->links[i].in_use) {
			return &p->links[i];
		}
	}

	return NULL;
}

rr_status_t rr_net_peers_add(rr_net_peers_t *p, const rr_net_peer_t *peer)
{
	if (peer->id <= 0 || peer->id == p->node_id || peer->host == NULL || peer->host[0] == '\0' ||
	    strlen(peer->host) > RR_NODE_HOST_MAX || peer->port == 0) {
		return RR_ERR_INVALID;
	}

	reap(p);

	if (rr_net_find_link(p, peer->id) != NULL) {
		return RR_OK;
	}

	rr_net_link_t *l = free_slot(p);

	if (l == NULL) {
		return RR_ERR_NOMEM;
	}

	if (lock_links(p) != RR_OK) {
		return RR_ERR_IO;
	}

	memset(l, 0, sizeof(*l));
	l->in_use = true;

	size_t slot = (size_t) (l - p->links);

	if (slot >= p->link_count) {
		p->link_count = slot + 1;
	}

	rr_status_t st = rr_net_link_init(p, l, peer);

	if (st == RR_OK) {
		l->active = true;
	} else {
		rr_net_link_destroy(l);
		memset(l, 0, sizeof(*l));
	}

	unlock_links(p);

	if (st == RR_OK) {
		rr_net_loop_post(l);
	}

	return st;
}

rr_status_t rr_net_peers_remove(rr_net_peers_t *p, int32_t id)
{
	reap(p);

	if (lock_links(p) != RR_OK) {
		return RR_ERR_IO;
	}

	rr_net_link_t *l = rr_net_find_link(p, id);

	if (l != NULL) {
		l->active = false;
	}

	unlock_links(p);

	if (l == NULL) {
		return RR_OK;
	}

	/* The loop lets the link go by itself: a dial to a dead host must not block the caller. */
	atomic_store(&l->removed, true);
	atomic_store(&l->kill, true);
	rr_net_loop_post(l);
	RR_LOG_INFO("link to node %d is removed", (int) id);

	return RR_OK;
}

void rr_net_peers_set_fresh(rr_net_peers_t *p, bool fresh)
{
	atomic_store(&p->fresh, fresh);
}

size_t rr_net_peers_take_fresh(rr_net_peers_t *p, int32_t *ids, size_t max)
{
	size_t n = 0;

	for (size_t i = 0; i < p->link_count && n < max; i++) {
		rr_net_link_t *l = &p->links[i];

		if (l->in_use && l->active && atomic_exchange(&l->fresh_unreported, false)) {
			ids[n++] = l->id;
		}
	}

	return n;
}

void rr_net_peers_close_link(rr_net_peers_t *p, int32_t id)
{
	rr_net_link_t *l = rr_net_find_link(p, id);

	if (l != NULL) {
		atomic_store(&l->kill, true);
		rr_net_loop_post(l);
	}
}

size_t rr_net_peers_take_progress(rr_net_peers_t *p, int32_t *ids, size_t max)
{
	size_t n = 0;

	for (size_t i = 0; i < p->link_count && n < max; i++) {
		rr_net_link_t *l = &p->links[i];

		if (!l->in_use || !l->active) {
			continue;
		}

		uint64_t seen = atomic_load(&l->frag_seen);

		if (seen != l->frag_reported) {
			l->frag_reported = seen;
			ids[n++] = l->id;
		}
	}

	return n;
}
