/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/storage/txlog.h"
#include "txn_flusher_internal.h"

/* Packed entry: kind (1), term (8), payload length (4), payload. Little-endian. */
#define RANGE_HDR 13u

static void put64(uint8_t *p, uint64_t v)
{
	for (unsigned i = 0; i < 8; i++) {
		p[i] = (uint8_t) (v >> (8 * i));
	}
}

static void put32(uint8_t *p, uint32_t v)
{
	for (unsigned i = 0; i < 4; i++) {
		p[i] = (uint8_t) (v >> (8 * i));
	}
}

static uint64_t get64(const uint8_t *p)
{
	uint64_t v = 0;

	for (unsigned i = 0; i < 8; i++) {
		v |= (uint64_t) p[i] << (8 * i);
	}

	return v;
}

static uint32_t get32(const uint8_t *p)
{
	uint32_t v = 0;

	for (unsigned i = 0; i < 4; i++) {
		v |= (uint32_t) p[i] << (8 * i);
	}

	return v;
}

rr_status_t rr_flusher_read_range_one(rr_flusher_t *f, rr_flush_req_t *req)
{
	uint32_t used = 0;
	uint32_t n = 0;
	uint32_t limit =
	    req->read_limit != 0 && req->read_limit < req->read_cap ? req->read_limit : req->read_cap;

	req->read_n = 0;
	req->read_used = 0;

	while (n < req->read_max) {
		uint64_t at_least = 0;

		/* A later entry that cannot fit is not read: its block header tells the size. */
		if (n > 0 && rr_txlog_payload_at_least(f->log, req->at_index + n, &at_least) == RR_OK &&
		    used + RANGE_HDR + at_least > limit) {
			break;
		}

		rr_txlog_entry_t e;
		rr_status_t st = rr_txlog_read(f->log, req->at_index + n, &f->rbuf, &e);

		if (st == RR_ERR_NOT_FOUND && n > 0) {
			break;
		}

		if (st != RR_OK) {
			return st;
		}

		uint64_t need = (uint64_t) RANGE_HDR + e.payload_len;

		if (n > 0 && used + need > limit) {
			break;
		}

		if (need > (uint64_t) req->read_cap - used) {
			req->payload_len = (uint32_t) need;

			return RR_ERR_INVALID;
		}

		uint8_t *p = req->read_buf + used;

		p[0] = e.kind;
		put64(p + 1, e.term);
		put32(p + 9, e.payload_len);

		if (e.payload_len > 0) {
			memcpy(p + RANGE_HDR, e.payload, e.payload_len);
		}

		used += (uint32_t) need;
		n++;
	}

	req->read_n = n;
	req->read_used = used;

	return RR_OK;
}

bool rr_flusher_range_next(const uint8_t *buf, uint32_t used, uint32_t *pos, rr_flusher_entry_t *e,
                           const uint8_t **payload)
{
	uint32_t at = *pos;

	if (used - at < RANGE_HDR) {
		return false;
	}

	const uint8_t *p = buf + at;
	uint32_t len = get32(p + 9);

	if (len > used - at - RANGE_HDR) {
		return false;
	}

	e->kind = p[0];
	e->term = get64(p + 1);
	e->payload_len = len;
	*payload = p + RANGE_HDR;
	*pos = at + RANGE_HDR + len;

	return true;
}
