#include "ratchet/core/endian.h"
#include "ratchet/core/limits.h"
#include "ratchet/format/txn_payload.h"

rr_status_t rr_txn_reader_open(const uint8_t *in, size_t avail, rr_txn_reader_t *r)
{
	if (avail < RR_TXN_PAYLOAD_FIXED_BYTES || avail > RR_TXN_ENTRY_MAX_BYTES) {
		return RR_ERR_CORRUPT;
	}

	uint8_t flags = in[1];

	if (in[0] != RR_TXN_PAYLOAD_VERSION || rr_get_le16(in + 2) != 0 ||
	    (flags & ~(RR_TXN_FLAG_DECISION | RR_TXN_FLAG_PRINCIPAL)) != 0 ||
	    flags == (RR_TXN_FLAG_DECISION | RR_TXN_FLAG_PRINCIPAL)) {
		return RR_ERR_CORRUPT;
	}

	uint32_t count = rr_get_le32(in + 4);
	size_t pos = RR_TXN_PAYLOAD_FIXED_BYTES;

	r->decision = 0;
	r->prepare_index = 0;
	r->principal = NULL;
	r->principal_len = 0;

	if (flags == RR_TXN_FLAG_DECISION) {
		if (count != 0 || avail != RR_TXN_DECISION_BYTES) {
			return RR_ERR_CORRUPT;
		}

		r->decision = 1;
		r->prepare_index = rr_get_le64(in + RR_TXN_PAYLOAD_FIXED_BYTES);
		pos = RR_TXN_DECISION_BYTES;
	} else if (flags == RR_TXN_FLAG_PRINCIPAL) {
		if (avail < pos + 2) {
			return RR_ERR_CORRUPT;
		}

		size_t plen = rr_get_le16(in + pos);

		if (plen == 0 || plen > RR_TXN_PRINCIPAL_MAX || avail - pos - 2 < plen) {
			return RR_ERR_CORRUPT;
		}

		r->principal = in + pos + 2;
		r->principal_len = plen;
		pos += 2 + plen;
	}

	if ((size_t) count > (avail - pos) / RR_TXN_MSG_MIN_BYTES) {
		return RR_ERR_CORRUPT;
	}

	r->msg_count = count;
	r->producer_id = rr_get_le64(in + 8);
	r->txn_seq = rr_get_le64(in + 16);
	r->commit_ts_us = rr_get_le64(in + 24);
	r->in = in;
	r->avail = avail;
	r->pos = pos;
	r->next_idx = 0;
	return RR_OK;
}

rr_status_t rr_txn_reader_next(rr_txn_reader_t *r, rr_txn_msg_t *m)
{
	if (r->next_idx >= r->msg_count || r->avail - r->pos < RR_TXN_MSG_MIN_BYTES) {
		return RR_ERR_CORRUPT;
	}

	size_t used;
	rr_status_t st = rr_record_decode(r->in + r->pos + RR_TXN_MSG_PREFIX_BYTES,
	                                  r->avail - r->pos - RR_TXN_MSG_PREFIX_BYTES, &m->rec, &used);

	if (st != RR_OK) {
		return st;
	}

	if (m->rec.offset_delta != 0 || m->rec.seq_delta != 0 || m->rec.ts_delta_us != 0) {
		return RR_ERR_CORRUPT;
	}

	m->topic_id = rr_get_le32(r->in + r->pos);
	r->pos += RR_TXN_MSG_PREFIX_BYTES + used;
	r->next_idx++;
	return RR_OK;
}

rr_status_t rr_txn_reader_finish(const rr_txn_reader_t *r)
{
	if (r->next_idx != r->msg_count || r->pos != r->avail) {
		return RR_ERR_CORRUPT;
	}

	return RR_OK;
}
