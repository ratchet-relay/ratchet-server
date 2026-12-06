/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "net_msg_internal.h"
#include "ratchet/core/endian.h"
#include "ratchet/net/frame.h"
#include "ratchet/net/msg.h"

size_t rr_net_msg_fixed_bytes(uint8_t type)
{
	switch (type) {
		case RR_CONSENSUS_VOTE_REQ:
			return 30;
		case RR_CONSENSUS_VOTE_RESP:
			return 19;
		case RR_CONSENSUS_APPEND_REQ:
			return 49;
		case RR_CONSENSUS_APPEND_RESP:
			return 26;
		case RR_CONSENSUS_SNAPSHOT_REQ:
			return 50;
		case RR_CONSENSUS_SNAPSHOT_RESP:
			return 35;
		case RR_CONSENSUS_TIMEOUT_NOW:
			return 13;
		default:
			return 0;
	}
}

rr_status_t rr_net_msg_size(const rr_consensus_msg_t *m, size_t *out)
{
	size_t n = rr_net_msg_fixed_bytes(m->type);

	if (n == 0 || m->candidate_id < 0 || m->leader_id < 0) {
		return RR_ERR_INVALID;
	}

	if (m->type == RR_CONSENSUS_APPEND_REQ) {
		if (m->entry_count > RR_NET_MSG_MAX_ENTRIES || (m->entry_count > 0 && m->entries == NULL)) {
			return RR_ERR_INVALID;
		}

		for (uint32_t i = 0; i < m->entry_count; i++) {
			const rr_consensus_entry_t *e = &m->entries[i];

			if (e->payload_len > RR_TXN_ENTRY_MAX_BYTES ||
			    (e->payload_len > 0 && e->payload == NULL)) {
				return RR_ERR_INVALID;
			}

			n += RR_NET_ENTRY_FIXED_BYTES + e->payload_len;

			if (n > RR_NET_FRAME_MAX_BODY) {
				return RR_ERR_INVALID;
			}
		}
	}

	if (m->type == RR_CONSENSUS_SNAPSHOT_REQ) {
		if (m->chunk_len > RR_NET_SNAPSHOT_CHUNK_MAX || (m->chunk_len > 0 && m->chunk == NULL)) {
			return RR_ERR_INVALID;
		}

		n += m->chunk_len;
	}

	*out = n;
	return RR_OK;
}

typedef struct writer {
	uint8_t *p;
} writer_t;

static void put8(writer_t *w, uint8_t v)
{
	*w->p++ = v;
}

static void put32(writer_t *w, uint32_t v)
{
	rr_put_le32(w->p, v);
	w->p += 4;
}

static void put64(writer_t *w, uint64_t v)
{
	rr_put_le64(w->p, v);
	w->p += 8;
}

static void put_entries(writer_t *w, const rr_consensus_msg_t *m)
{
	for (uint32_t i = 0; i < m->entry_count; i++) {
		const rr_consensus_entry_t *e = &m->entries[i];

		put8(w, e->kind);
		put64(w, e->term);
		put32(w, e->payload_len);

		if (e->payload_len > 0) {
			memcpy(w->p, e->payload, e->payload_len);
			w->p += e->payload_len;
		}
	}
}

rr_status_t rr_net_msg_encode(const rr_consensus_msg_t *m, uint8_t *out, size_t cap, size_t *len)
{
	size_t need;
	rr_status_t st = rr_net_msg_size(m, &need);
	writer_t w = {out};

	if (st != RR_OK) {
		return st;
	}

	if (cap < need) {
		return RR_ERR_INVALID;
	}

	put8(&w, m->type);
	put64(&w, m->term);

	switch (m->type) {
		case RR_CONSENSUS_VOTE_REQ:
			put8(&w, m->prevote != 0);
			put32(&w, (uint32_t) m->candidate_id);
			put64(&w, m->last_log_idx);
			put64(&w, m->last_log_term);
			break;
		case RR_CONSENSUS_VOTE_RESP:
			put8(&w, m->prevote != 0);
			put64(&w, m->request_term);
			put8(&w, m->vote_granted != 0);
			break;
		case RR_CONSENSUS_APPEND_REQ:
			put32(&w, (uint32_t) m->leader_id);
			put64(&w, m->msg_id);
			put64(&w, m->prev_log_idx);
			put64(&w, m->prev_log_term);
			put64(&w, m->leader_commit);
			put32(&w, m->entry_count);
			put_entries(&w, m);
			break;
		case RR_CONSENSUS_SNAPSHOT_REQ:
			put32(&w, (uint32_t) m->leader_id);
			put64(&w, m->msg_id);
			put64(&w, m->snapshot_index);
			put64(&w, m->snapshot_term);
			put64(&w, m->chunk_offset);
			put8(&w, m->last_chunk != 0);
			put32(&w, m->chunk_len);

			if (m->chunk_len > 0) {
				memcpy(w.p, m->chunk, m->chunk_len);
				w.p += m->chunk_len;
			}

			break;
		case RR_CONSENSUS_SNAPSHOT_RESP:
			put64(&w, m->msg_id);
			put64(&w, m->snapshot_index);
			put64(&w, m->chunk_offset);
			put8(&w, m->success != 0);
			put8(&w, m->last_chunk != 0);
			break;
		case RR_CONSENSUS_TIMEOUT_NOW:
			put32(&w, (uint32_t) m->leader_id);
			break;
		default:
			put64(&w, m->msg_id);
			put8(&w, m->success != 0);
			put64(&w, m->current_idx);
			break;
	}

	*len = need;
	return RR_OK;
}
