/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <string.h>

#include "net_msg_internal.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/limits.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/msg.h"

typedef struct reader {
	const uint8_t *p;
	size_t left;
	bool bad;
} reader_t;

static bool take(reader_t *r, size_t n)
{
	if (r->bad || r->left < n) {
		r->bad = true;
		return false;
	}

	return true;
}

static uint8_t get8(reader_t *r)
{
	if (!take(r, 1)) {
		return 0;
	}

	r->left--;
	return *r->p++;
}

static uint8_t get_bool(reader_t *r)
{
	uint8_t v = get8(r);

	if (v > 1) {
		r->bad = true;
	}

	return v;
}

static uint32_t get32(reader_t *r)
{
	if (!take(r, 4)) {
		return 0;
	}

	uint32_t v = rr_get_le32(r->p);

	r->p += 4;
	r->left -= 4;
	return v;
}

static int32_t get_id(reader_t *r)
{
	uint32_t v = get32(r);

	if (v > INT32_MAX) {
		r->bad = true;
		return 0;
	}

	return (int32_t) v;
}

static uint64_t get64(reader_t *r)
{
	if (!take(r, 8)) {
		return 0;
	}

	uint64_t v = rr_get_le64(r->p);

	r->p += 8;
	r->left -= 8;
	return v;
}

static void read_entries(reader_t *r, rr_net_decoded_t *d)
{
	uint32_t count = d->msg.entry_count;

	for (uint32_t i = 0; i < count && !r->bad; i++) {
		rr_consensus_entry_t *e = &d->entries[i];

		e->index = 0;
		e->kind = get8(r);
		e->term = get64(r);
		e->payload_len = get32(r);

		if (r->bad || e->payload_len > RR_TXN_ENTRY_MAX_BYTES || !take(r, e->payload_len)) {
			r->bad = true;
			return;
		}

		e->payload = r->p;
		r->p += e->payload_len;
		r->left -= e->payload_len;
	}
}

/* Reads the type-specific fields. For APPEND_REQ it sizes and allocates the entry array. */
static void read_fields(reader_t *r, rr_net_decoded_t *d)
{
	rr_consensus_msg_t *m = &d->msg;

	switch (m->type) {
		case RR_CONSENSUS_VOTE_REQ:
			m->prevote = get_bool(r);
			m->candidate_id = get_id(r);
			m->last_log_idx = get64(r);
			m->last_log_term = get64(r);
			break;
		case RR_CONSENSUS_VOTE_RESP:
			m->prevote = get_bool(r);
			m->request_term = get64(r);
			m->vote_granted = get_bool(r);
			break;
		case RR_CONSENSUS_APPEND_REQ:
			m->leader_id = get_id(r);
			m->msg_id = get64(r);
			m->prev_log_idx = get64(r);
			m->prev_log_term = get64(r);
			m->leader_commit = get64(r);
			m->entry_count = get32(r);

			/* Each entry takes at least its fixed bytes, so the count is bounded by the body. */
			if (!r->bad && (m->entry_count > RR_NET_MSG_MAX_ENTRIES ||
			                (size_t) m->entry_count * RR_NET_ENTRY_FIXED_BYTES > r->left)) {
				r->bad = true;
			}

			if (!r->bad && m->entry_count > 0) {
				d->entries = rr_zalloc(RR_MEM_NET, m->entry_count, sizeof(*d->entries));

				if (d->entries == NULL) {
					r->bad = true;
					return;
				}

				m->entries = d->entries;
				read_entries(r, d);
			}

			break;
		case RR_CONSENSUS_SNAPSHOT_REQ:
			m->leader_id = get_id(r);
			m->msg_id = get64(r);
			m->snapshot_index = get64(r);
			m->snapshot_term = get64(r);
			m->chunk_offset = get64(r);
			m->last_chunk = get_bool(r);
			m->chunk_len = get32(r);

			if (r->bad || m->chunk_len > RR_NET_SNAPSHOT_CHUNK_MAX || !take(r, m->chunk_len)) {
				r->bad = true;
				return;
			}

			m->chunk = r->p;
			r->p += m->chunk_len;
			r->left -= m->chunk_len;
			break;
		case RR_CONSENSUS_SNAPSHOT_RESP:
			m->msg_id = get64(r);
			m->snapshot_index = get64(r);
			m->chunk_offset = get64(r);
			m->success = get_bool(r);
			m->last_chunk = get_bool(r);
			break;
		case RR_CONSENSUS_TIMEOUT_NOW:
			m->leader_id = get_id(r);
			break;
		default:
			m->msg_id = get64(r);
			m->success = get_bool(r);
			m->current_idx = get64(r);
			break;
	}
}

rr_status_t rr_net_msg_decode(const uint8_t *body, size_t len, rr_net_decoded_t *out)
{
	reader_t r = {body, len, false};

	memset(out, 0, sizeof(*out));
	out->msg.type = get8(&r);

	if (rr_net_msg_fixed_bytes(out->msg.type) == 0) {
		return RR_ERR_CORRUPT;
	}

	out->msg.term = get64(&r);
	read_fields(&r, out);

	if (r.bad || r.left != 0) {
		rr_net_decoded_release(out);
		return RR_ERR_CORRUPT;
	}

	return RR_OK;
}

void rr_net_decoded_release(rr_net_decoded_t *d)
{
	rr_free(d->entries);
	d->entries = NULL;
	d->msg.entries = NULL;
	d->msg.entry_count = 0;
}
