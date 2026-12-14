/* SPDX-License-Identifier: AGPL-3.0-only */

#include "consensus_internal.h"
#include "ratchet/core/mem.h"

static rr_cons_inflight_t *slot(rr_consensus_t *c, int32_t peer)
{
	for (size_t i = 0; i < c->peer_count; i++) {
		if (c->peers[i] == peer) {
			return &c->inflight[i];
		}
	}

	return NULL;
}

rr_status_t rr_cons_inflight_init(rr_consensus_t *c, uint32_t cap)
{
	c->inflight_cap = cap > RR_CONSENSUS_INFLIGHT_MAX ? RR_CONSENSUS_INFLIGHT_MAX : cap;
	c->inflight = rr_zalloc(RR_MEM_CONSENSUS, RR_CONSENSUS_PEERS_MAX, sizeof(*c->inflight));
	return c->inflight != NULL ? RR_OK : RR_ERR_NOMEM;
}

void rr_consensus_set_max_inflight(rr_consensus_t *c, uint32_t limit)
{
	if (limit == 0) {
		limit = 1;
	}

	c->inflight_cap = limit > RR_CONSENSUS_INFLIGHT_MAX ? RR_CONSENSUS_INFLIGHT_MAX : limit;
}

void rr_cons_inflight_free(rr_consensus_t *c)
{
	for (size_t i = 0; c->inflight != NULL && i < RR_CONSENSUS_PEERS_MAX; i++) {
		rr_free(c->inflight[i].ids);
	}

	rr_free(c->inflight);
	c->inflight = NULL;
}

size_t rr_cons_inflight_count(rr_consensus_t *c, int32_t peer)
{
	const rr_cons_inflight_t *f = slot(c, peer);

	return f != NULL ? f->count : 0;
}

void rr_cons_inflight_push(rr_consensus_t *c, int32_t peer, uint64_t msg_id, uint64_t now_us)
{
	rr_cons_inflight_t *f = slot(c, peer);

	if (f == NULL || f->count >= c->inflight_cap) {
		return;
	}

	if (f->count == 0) {
		f->since_us = now_us;
	}

	f->ids[(f->head + f->count) % RR_CONSENSUS_INFLIGHT_MAX] = msg_id;
	f->count++;
}

/* A response for msg_id also answers every older message: the link keeps order. */
void rr_cons_inflight_ack(rr_consensus_t *c, int32_t peer, uint64_t msg_id, uint64_t now_us)
{
	rr_cons_inflight_t *f = slot(c, peer);

	while (f != NULL && f->count > 0 && f->ids[f->head] <= msg_id) {
		f->head = (f->head + 1) % RR_CONSENSUS_INFLIGHT_MAX;
		f->count--;
		f->since_us = now_us;
	}
}

/* A dropped message never gets an answer. After the timeout the ring is cleared and Raft resends.
 */
bool rr_cons_inflight_expire(rr_consensus_t *c, int32_t peer, uint64_t now_us)
{
	rr_cons_inflight_t *f = slot(c, peer);

	if (f == NULL || f->count == 0 || now_us - f->since_us < c->inflight_timeout_us) {
		return false;
	}

	f->head = 0;
	f->count = 0;

	return true;
}

rr_status_t rr_cons_inflight_add(rr_consensus_t *c, size_t idx)
{
	rr_cons_inflight_t *f = &c->inflight[idx];

	if (f->ids == NULL) {
		f->ids = rr_zalloc(RR_MEM_CONSENSUS, RR_CONSENSUS_INFLIGHT_MAX, sizeof(*f->ids));
	}

	f->head = 0;
	f->count = 0;
	return f->ids != NULL ? RR_OK : RR_ERR_NOMEM;
}

void rr_cons_inflight_drop(rr_consensus_t *c, size_t idx)
{
	rr_cons_inflight_t gone = c->inflight[idx];

	/* The ring goes to the first free slot, where the next peer takes it. */
	for (size_t i = idx; i + 1 < c->peer_count; i++) {
		c->inflight[i] = c->inflight[i + 1];
	}

	c->inflight[c->peer_count - 1] = gone;
}

bool rr_cons_log_read_used(rr_consensus_t *c, int32_t peer)
{
	const rr_cons_inflight_t *f = slot(c, peer);

	return f != NULL && f->log_read;
}

void rr_cons_log_read_mark(rr_consensus_t *c, int32_t peer)
{
	rr_cons_inflight_t *f = slot(c, peer);

	if (f != NULL) {
		f->log_read = true;
	}
}

void rr_cons_log_reads_reset(rr_consensus_t *c)
{
	for (size_t i = 0; i < c->peer_count; i++) {
		c->inflight[i].log_read = false;
	}
}

void rr_cons_sent_note(rr_consensus_t *c, int32_t peer, uint64_t index, uint64_t term,
                       uint64_t lead_term)
{
	rr_cons_inflight_t *f = slot(c, peer);

	if (f != NULL) {
		f->sent_index = index;
		f->sent_term = term;
		f->sent_lead_term = lead_term;
	}
}

bool rr_cons_sent_term(rr_consensus_t *c, int32_t peer, uint64_t index, uint64_t lead_term,
                       uint64_t *term)
{
	const rr_cons_inflight_t *f = slot(c, peer);

	if (f == NULL || f->sent_index == 0 || f->sent_index != index ||
	    f->sent_lead_term != lead_term) {
		return false;
	}

	*term = f->sent_term;

	return true;
}
