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
	c->inflight_ids = rr_zalloc(
	    RR_MEM_CONSENSUS, RR_CONSENSUS_PEERS_MAX * RR_CONSENSUS_INFLIGHT_MAX, sizeof(uint64_t));

	if (c->inflight == NULL || c->inflight_ids == NULL) {
		return RR_ERR_NOMEM;
	}

	for (size_t i = 0; i < RR_CONSENSUS_PEERS_MAX; i++) {
		c->inflight[i].ids = &c->inflight_ids[i * RR_CONSENSUS_INFLIGHT_MAX];
	}

	return RR_OK;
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
	rr_free(c->inflight);
	rr_free(c->inflight_ids);
	c->inflight = NULL;
	c->inflight_ids = NULL;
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

void rr_cons_inflight_reset(rr_consensus_t *c, size_t idx)
{
	c->inflight[idx].head = 0;
	c->inflight[idx].count = 0;
}

void rr_cons_inflight_drop(rr_consensus_t *c, size_t idx)
{
	rr_cons_inflight_t gone = c->inflight[idx];

	for (size_t i = idx; i + 1 < RR_CONSENSUS_PEERS_MAX; i++) {
		c->inflight[i] = c->inflight[i + 1];
	}

	c->inflight[RR_CONSENSUS_PEERS_MAX - 1] = gone;
	rr_cons_inflight_reset(c, RR_CONSENSUS_PEERS_MAX - 1);
}
