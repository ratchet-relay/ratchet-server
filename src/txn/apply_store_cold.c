/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/mem.h"
#include "txn_writer_internal.h"

/* Give b room for an entry of need bytes. Only a buffer that holds no entry may move. */
static rr_status_t reserve(apply_cold_buf_t *b, size_t need)
{
	if (b->data != NULL && b->cap >= need) {
		return RR_OK;
	}

	uint8_t *data = rr_realloc(RR_MEM_TXN, b->data, need);

	if (data == NULL) {
		return RR_ERR_NOMEM;
	}

	b->data = data;
	b->cap = need;
	return RR_OK;
}

rr_status_t rr_apply_store_cold_next(apply_store_t *s, uint64_t index, rr_txlog_entry_t *out,
                                     bool *wait, size_t *need)
{
	uint64_t written = rr_apply_writer_written(s);

	*wait = false;
	*need = APPLY_COLD_BUF_BYTES;

	for (;;) {
		apply_cold_buf_t *b = &s->cold_bufs[s->cold_cur];
		size_t used = 0;

		if (b->used != 0 && written >= b->last) {
			b->used = 0;
		}

		if (b->used == 0 && reserve(b, *need) != RR_OK) {
			return RR_ERR_NOMEM;
		}

		rr_status_t st =
		    s->cold_read(s->cold_ctx, index, b->data + b->used, b->cap - b->used, &used, out);

		if (st == RR_OK) {
			b->first = b->used == 0 ? index : b->first;
			b->last = index;
			b->used += used;
			return RR_OK;
		}

		/* RR_ERR_INVALID with more bytes than it was given: the entry does not fit. */
		if (st != RR_ERR_INVALID || used <= b->cap - b->used) {
			return st;
		}

		if (b->used == 0) {
			*need = used;
			continue;
		}

		apply_cold_buf_t *other = &s->cold_bufs[(s->cold_cur + 1u) % APPLY_COLD_BUFS];

		if (other->used != 0 && written < other->last) {
			*wait = true;
			return RR_OK;
		}

		other->used = 0;
		s->cold_cur = (s->cold_cur + 1u) % APPLY_COLD_BUFS;
	}
}

void rr_apply_store_cold_free(apply_store_t *s)
{
	for (uint32_t i = 0; i < APPLY_COLD_BUFS; i++) {
		rr_free(s->cold_bufs[i].data);
		s->cold_bufs[i] = (apply_cold_buf_t) {0};
	}

	s->cold_cur = 0;
}
