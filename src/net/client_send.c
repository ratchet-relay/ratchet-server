/* SPDX-License-Identifier: AGPL-3.0-only */

#include "net_client_internal.h"
#include "ratchet/core/assert.h"
#include "ratchet/core/mem.h"

static uint16_t bit_of(const rr_net_send_entry_t *e)
{
	if (e->what == RR_NET_SEND_FEED) {
		return RR_NET_SEND_FEED_BIT(e->feed);
	}

	return RR_NET_SEND_BIT(e->what);
}

void rr_net_send_push(rr_net_send_queue_t *q, uint8_t what, uint8_t feed, const uint8_t *data,
                      size_t len)
{
	RR_ASSERT(q->count < RR_NET_SEND_ENTRIES);

	rr_net_send_entry_t *e = &q->entries[(q->head + q->count) % RR_NET_SEND_ENTRIES];

	e->data = data;
	e->len = len;
	e->what = what;
	e->feed = feed;
	q->count++;
	q->bytes += len;
	q->busy |= bit_of(e);
}

/* The head entry is sent: its area is free again. */
static void pop(rr_net_send_queue_t *q)
{
	rr_net_send_entry_t *e = &q->entries[q->head];

	q->busy &= (uint16_t) ~bit_of(e);

	if (e->what == RR_NET_SEND_BODY && q->big != NULL && e->data == q->big) {
		rr_free(q->big);
		q->big = NULL;
	}

	q->head = (q->head + 1u) % RR_NET_SEND_ENTRIES;
	q->count--;
	q->sent = 0;
}

bool rr_net_send_flush(rr_net_send_queue_t *q, rr_net_conn_t *c, bool *moved, rr_net_io_t *want)
{
	*want = RR_NET_IO_DONE;

	while (q->count > 0) {
		const rr_net_send_entry_t *e = &q->entries[q->head];
		size_t n = 0;
		rr_net_io_t r = rr_net_conn_write(c, e->data + q->sent, e->len - q->sent, &n);

		if (r == RR_NET_IO_CLOSED) {
			return false;
		}

		if (r != RR_NET_IO_DONE) {
			*want = r;
			return true;
		}

		*moved = *moved || n > 0;
		q->sent += n;
		q->bytes -= n;

		if (q->sent == e->len) {
			pop(q);
		}
	}

	return true;
}

void rr_net_send_clear(rr_net_send_queue_t *q)
{
	rr_free(q->big);
	q->big = NULL;
	q->head = 0;
	q->count = 0;
	q->sent = 0;
	q->bytes = 0;
	q->busy = 0;
}
