#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/limits.h"
#include "ratchet/format/txn_payload.h"

static rr_status_t msg_size(const rr_txn_msg_t *m, size_t *out)
{
	if (m->rec.offset_delta != 0 || m->rec.seq_delta != 0 || m->rec.ts_delta_us != 0) {
		return RR_ERR_INVALID;
	}

	size_t rec_len;
	rr_status_t st = rr_record_size(&m->rec, &rec_len);

	if (st != RR_OK) {
		return st;
	}

	*out = RR_TXN_MSG_PREFIX_BYTES + rec_len;
	return RR_OK;
}

rr_status_t rr_txn_payload_size(const rr_txn_payload_t *p, size_t *out)
{
	if (p->msgs == NULL && p->msg_count > 0) {
		return RR_ERR_INVALID;
	}

	size_t total = RR_TXN_PAYLOAD_FIXED_BYTES;

	for (uint32_t i = 0; i < p->msg_count; i++) {
		size_t len;
		rr_status_t st = msg_size(&p->msgs[i], &len);

		if (st != RR_OK) {
			return st;
		}

		total += len;

		if (total > RR_TXN_ENTRY_MAX_BYTES) {
			return RR_ERR_INVALID;
		}
	}

	*out = total;
	return RR_OK;
}

void rr_txn_payload_head_encode(uint8_t *out, uint32_t msg_count, uint64_t producer_id,
                                uint64_t txn_seq, uint64_t commit_ts_us)
{
	out[0] = RR_TXN_PAYLOAD_VERSION;
	out[1] = 0;
	rr_put_le16(out + 2, 0);
	rr_put_le32(out + 4, msg_count);
	rr_put_le64(out + 8, producer_id);
	rr_put_le64(out + 16, txn_seq);
	rr_put_le64(out + 24, commit_ts_us);
}

void rr_txn_decision_encode(uint8_t *out, uint64_t producer_id, uint64_t txn_seq,
                            uint64_t commit_ts_us, uint64_t prepare_index)
{
	rr_txn_payload_head_encode(out, 0, producer_id, txn_seq, commit_ts_us);
	out[1] = RR_TXN_FLAG_DECISION;
	rr_put_le64(out + RR_TXN_PAYLOAD_FIXED_BYTES, prepare_index);
}

size_t rr_txn_prepare_head_encode(uint8_t *out, uint32_t msg_count, uint64_t producer_id,
                                  uint64_t txn_seq, uint64_t commit_ts_us, const uint8_t *principal,
                                  size_t principal_len)
{
	if (principal == NULL || principal_len == 0 || principal_len > RR_TXN_PRINCIPAL_MAX) {
		return 0;
	}

	rr_txn_payload_head_encode(out, msg_count, producer_id, txn_seq, commit_ts_us);
	out[1] = RR_TXN_FLAG_PRINCIPAL;
	rr_put_le16(out + RR_TXN_PAYLOAD_FIXED_BYTES, (uint16_t) principal_len);
	memcpy(out + RR_TXN_PAYLOAD_FIXED_BYTES + 2, principal, principal_len);
	return RR_TXN_PAYLOAD_FIXED_BYTES + 2 + principal_len;
}

rr_status_t rr_txn_payload_encode(const rr_txn_payload_t *p, uint8_t *out, size_t cap, size_t *len)
{
	size_t size;
	rr_status_t st = rr_txn_payload_size(p, &size);

	if (st != RR_OK) {
		return st;
	}

	if (size > cap) {
		return RR_ERR_INVALID;
	}

	rr_txn_payload_head_encode(out, p->msg_count, p->producer_id, p->txn_seq, p->commit_ts_us);

	size_t pos = RR_TXN_PAYLOAD_FIXED_BYTES;

	for (uint32_t i = 0; i < p->msg_count; i++) {
		size_t rec_len;

		rr_put_le32(out + pos, p->msgs[i].topic_id);
		pos += RR_TXN_MSG_PREFIX_BYTES;
		st = rr_record_encode(&p->msgs[i].rec, out + pos, cap - pos, &rec_len);

		if (st != RR_OK) {
			return st;
		}

		pos += rec_len;
	}

	*len = pos;
	return RR_OK;
}
